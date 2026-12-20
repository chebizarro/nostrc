# Decision-sheet input dump (snapshot 2026-11-22; read instead of bd)


## nostrc-0b99 [open] P2 Raise with marmot-protocol/MDK: enforce the 0x8006 required_member_roles invariant in the resulting-epoch check
root: nostrc-0b99 — Raise with marmot-protocol/MDK: enforce the 0x8006 required_member_roles invaria
why on sheet: ceremony

**description:** Slice I review L1 (W24b). agent-text-stream-quic-v1.md makes 'every current member LeafNode advertises every role capability named by required_member_roles' a resulting-epoch invariant that runs on every Commit. libmarmot 0.12.0 enforces it on every leaf (Welcome tree, load, and with slice H every Commit's resulting epoch: mls_adopted_leaf_check). MDK v0.11.0 enforces roles only on invitees (key_package.rs:233,298; send.rs:210) and on a joiner's own capabilities (group_lifecycle.rs:1289); its resulting-epoch check validate_resulting_leaf_capabilities (cgka-engine/src/app_components.rs:1252-1288) checks required_capabilities and required components but not roles, and its outbound UpdateAppComponents path (app_components.rs:555-580) skips them too. So a crafted or third-party Commit that leaves a role-less leaf in a group requiring receive (an Add of a KeyPackage without 0xF2D1, or an admin adding 0x8006 to a group with such a member) is accepted by MDK members and refused by libmarmot (Welcome: MARMOT_ERR_VALIDATION; after slice H: the member falls behind). No legitimate White Noise group triggers it (every marmot-app since 0.9.0 advertises all three roles; the invite precheck refuses role-less invitees). Ask upstream to merge required_role_capabilities_from_group() into validate_resulting_leaf_capabilities() and the UpdateAppComponents check, citing the spec text. libmarmot keeps the spec behaviour (documented in libmarmot/README.md 'Adopted profile'). When slice H lands, such a refusal must surface as change-refused / fell behind, not a silent stall.


## nostrc-0cfsg.11 [in_progress] P2 Investigate macOS sanitizer main-thread heartbeat CI failure without weakening latency guard
root: nostrc-0cfsg.36 — Nonblocking qualification/profile hardening and unrelated bug follow-ups (histor
why on sheet: ceremony

**description:** NONBLOCKING FOLLOW-UP under owner delivery reset 2026-10-25 (.39). This issue is not a prerequisite to the three delivery outcomes or W12/default activation. It remains unresolved; no repair, qualification success or history deletion is claimed. Invoked routes must still report failures/refusals honestly and preserve safety. The original scope below is retained as technical/history context; old delivery quotas, benchmark mandates, universal custody/profile parity and conditional W11 cutover requirements are superseded as delivery blockers.

Original scope:
Observed master5467c02d1 nostrc-ci run38833745982 job116758090689: test_nostr_gobject_main_thread_latency registration227 aborts missed_count3>2, heartbeatcount18 max_gap60.3ms;267other registrations execute, no sanitizer diagnostic in failed step. Relevant source/test unchanged from preceding successful foundation; timing sensitivity plausible but cause unconfirmed. Preserve failure; no exclusion, threshold relaxation, sleep or retry-as-acceptance. Isolate source/runtime/scheduler/fixture cause with bounded evidence before any change. Does not authorize broad Nostr runtime edits.

**acceptance_criteria:** Nonblocking follow-up only. Original technical findings/evidence remain unresolved; no delivery acceptance obligation, quotas or universal parity requirement. A future separately scoped repair must retain honest results.

**notes:** Phase 1 bounded evidence (2026-10-15 local): no production/runtime/test/registration edits, no merge/push. Exact failed SHA 5467c02d11f74efc1a85c833024efb654bbf98b5 archived to /tmp/nostrc-0cfsg11-4uwk7Y; matching local nostrdb gitlink 2d459e8; native arm64 Debug ASan+UBSan target-only build succeeded. One unmodified CTest run with sandbox-exec deny network*: 4/4 GLib cases pass, heartbeat9 missed0 maxgap12.5ms; NOT CI reproduction/acceptance. Local macOS27.0.1 GLib2.90.0 differs from hosted SDK26/GLib2.88.3 and dependencies. Source invariant test_main_thread_forbidden_calls.c:159-175,215-219 is count>5 and at most2 inter-callback monotonic gaps strictly>50000us, not per-op timing or a max-gap ceiling. Timer added:187, main context manually pumped after50 subscribe/poll/unsubscribe cycles and20 existing 5ms sleeps:190-205. First interval unobserved (last_beat_us=0); final post-dispatch sleep unobserved; main_thread stored but never asserted. Fixture creates unique empty64MB local NDB with1 ingester and shuts down global store: tests/testkit/gnostr-testkit.c:36-65,135-151. Call chain nostr_ndb_store.c:350-367 -> storage_ndb.c:914-998 -> vendored ndb monitor mutex/allocation/try-pop/destruction; not relay I/O or wait_for_notes. Record-only temporary Mach-thread-CPU trace: all50 cycles before first beat, subscribe total3.537ms max0.290ms, poll max0.004ms, unsubscribe max0.021ms; all10 beats in trailing dispatch phase, missed0 maxgap12.7ms;20 existing sleeps total120.870ms wall/0.471ms threadCPU. Instrumentation perturbs timing; does not explain CI. Deterministic unchanged heartbeat callback clock probe proves first500ms delay invisible, exactly50ms not counted,50.001ms counted, third qualifying gap would fail; one1000ms gap counts once. CI raw job log confirms overlap with marmot_test_interop under ctest-j2; contention plausible, not causal proof. Registration CMakeLists:483-487 is direct binary TIMEOUT90; GnTest helper adds hardening/sanitizers, not serial scheduling. Since d25102af relevant test/runtime/fixture unchanged; GnTest helper changed metadata, no demonstrated runtime-registration fault. No narrowly established causal fixture/registration defect, so no c


## nostrc-0cfsg.11.1 [in_progress] P2 W11 heartbeat: observe inherited Darwin bg/QoS/timer-coalescing with record-only probe + child-local foreground counterfactual
root: nostrc-0cfsg.36 — Nonblocking qualification/profile hardening and unrelated bug follow-ups (histor
why on sheet: ceremony

**description:** NONBLOCKING FOLLOW-UP under owner delivery reset 2026-10-25 (.39). This issue is not a prerequisite to the three delivery outcomes or W12/default activation. It remains unresolved; no repair, qualification success or history deletion is claimed. Invoked routes must still report failures/refusals honestly and preserve safety. The original scope below is retained as technical/history context; old delivery quotas, benchmark mandates, universal custody/profile parity and conditional W11 cutover requirements are superseded as delivery blockers.

Original scope:
Bounded child of .11 (base master 663edcd70). Determine whether Darwin background/QoS/timer coalescing can be OBSERVED with record-only thread-CPU + control-timer metrics and a supported child-local foreground prerequisite (taskpolicy -B / setpriority(PRIO_DARWIN_PROCESS,0,0)) without privilege/global policy/threshold change. Local taskpolicy -b repro does NOT prove hosted cause. Deliver: local positive/negative/record-only proof; hosted probe integrated in .github/workflows/nostrc-ci.yml legacy macOS seam; repair only if demonstrated. Guard unchanged: gap>50ms strict, missed<=2, beats>5, 50 cycles, TIMEOUT 90, sanitizers, negative controls. Out of scope: other workflows, resources/realization/dependency-worker, namespace helper/dependency-tests/dependency-broad, audit/runledger, JSON-GLib/fuzz, keychain, public relays, W12/default/protection cutover.

**acceptance_criteria:** Nonblocking follow-up only. Original technical findings/evidence remain unresolved; no delivery acceptance obligation, quotas or universal parity requirement. A future separately scoped repair must retain honest results.

**notes:** 2026-10-23 local commit 2417321339b330b9d00d049f37752292dc637dac (test/CI diagnostic only, no bump, not pushed). Local findings: getpriority(PRIO_DARWIN_PROCESS)=1 under taskpolicy -b is observable; bg process shows ~0.2ms main-thread CPU over ~1s wall, control sleeper ~195ms late, same as heartbeat gaps; plain GLib timer loop reproduces without store code. taskpolicy -B -p is INEFFECTIVE (returns 0, flag stays 1, 3/3 still fail). Child-local setpriority(PRIO_DARWIN_PROCESS,0,0) via probe launcher: outer-bg inherit FAIL, fg PASS (same binary/command, plain+loaded). First CPU metric (clock_gettime THREAD_CPUTIME) returned wall epoch inside the ASan test binary, cause not found; replaced by mach thread_info; sched-env-thread-cpu case + mutant lock it. Guard unchanged. Hosted probe step added to nostrc-ci.yml (record-only, continue-on-error, always exit0). Hosted H1/H2/H3 UNTESTED; no repair landed. Report docs/reviews/heartbeat-scheduling-probe-2026-10-23.md; evidence /tmp/nostrc-heartbeat-sched-20261023 (SHA256SUMS). One bounded code-review done; fixes applied (launcher clock, loaded variants, errno, bash invocation). Full ctest not run (single-target change). Awaiting parent landing then actual hosted run.
2026-10-23 parent review applied: control sleeper thread and diagnostic case now OPT-IN (NOSTRC_HEARTBEAT_CONTROL=1 / NOSTRC_HEARTBEAT_DIAGNOSTICS=1, set only by probe script); default CTest = original 8 cases, control_thread=off; probe records policy before/after, setpriority rc and all return codes. Final local commit 8fe8f58e9ded3b3b5f69d7b361f6c6e4fe18def2 (amended, parent 663edcd70). Fresh all-default build+full CTest and any Linux NOT RUN (parent integration owns). Hosted H1/H2/H3 still UNTESTED; .11 stays OPEN.
2026-10-23 parent portability/ownership fixes: thread_cpu_us unavailable sentinel (-1) off Apple/POSIX-clock, diag case skips; busy-loop loaded variants removed from probe (historical proofs kept). New local commit d232d31b71edc80aae25961d751e077ce914a4ae on top of 8fe8f58e9. Default 8 cases/ctest #228 pass; probe plain+outer-bg rc logged; mutant fails. Fresh all-default build, full CTest, Linux/Windows compile NOT RUN (parent). Hosted H1-H3 unte


## nostrc-0cfsg.23 [in_progress] P2 Establish safe unified adapter descendant custody
root: nostrc-0cfsg.36 — Nonblocking qualification/profile hardening and unrelated bug follow-ups (histor
why on sheet: ceremony

**description:** NONBLOCKING FOLLOW-UP under owner delivery reset 2026-10-25 (.39). This issue is not a prerequisite to the three delivery outcomes or W12/default activation. It remains unresolved; no repair, qualification success or history deletion is claimed. Invoked routes must still report failures/refusals honestly and preserve safety. The original scope below is retained as technical/history context; old delivery quotas, benchmark mandates, universal custody/profile parity and conditional W11 cutover requirements are superseded as delivery blockers.

Original scope:
Follow-up from nostrc-0cfsg.22 bounded wrapper cancellation correction. The inherited unwrapped scripts/test-gate.sh cleanup captures numeric descendant PIDs via ps ancestry, then signals them without an identity reservation. Parent explicitly retains that baseline byte-for-byte in .22 to preserve existing stubborn CTest cleanup. PID exit/reuse between capture and signal is a plausible ownership risk; no exploitation or sibling-kill reproduction is claimed. Assess a bounded cross-platform ownership solution that preserves escaped CTest child cleanup, cancellation raw output, final negative receipts and sibling survival without delayed/unreserved positive-PID signals. This task is not solved by the wrapper-only reserved-group path and must not be represented as complete arbitrary-tree cleanup.

**acceptance_criteria:** Nonblocking follow-up only. Original technical findings/evidence remain unresolved; no delivery acceptance obligation, quotas or universal parity requirement. A future separately scoped repair must retain honest results.

**notes:** Parent abandoned the unaccepted reserved-wrapper draft, not landing it. Complete archive outside repo: /tmp/nostrc-022-abandoned-wrapper-draft (draft.patch, both draft sources, ABANDONED.txt, reusable wrapped-CTest probe and actual topology logs). Baseline source eee130177/review83dfea3. Actual immutable Linuxarm64 image e965b342b0aa8c9c2fb9b1cd5b96230e711f630ac5bae90923df4619fa30ca5c: private_bus/display/nested draft probes ALL fail owned TERM-ignoring CTest descendant exit assertion; separate CTest PGID survives while backend finalizes cancelled/failure and negative diagnostic/complete eligibility. That is a reproduced abandoned-DRAFT regression, NOT proof of baseline exploitation. Prior wrapped-command-only positive results are also abandoned-draft evidence, not current supported acceptance. Inherited baseline unwrapped numeric ps-descendant capture/signal remains a plausible ownership/PID-reuse limitation, no demonstrated exploitation/sibling killing; parent retains it exactly for current legacy CTest behavior. .22 resolves unsafe newly-advertised wrapped command/build_contract surface by pre-launch explicit unsupported-custody refusal, not architecture expansion. Future safe unified custody and broader wrapped acceptance remain here; .8 stays open. No bump internal testing.
Delivery reconciliation 2026-10-25: retained as a nonblocking follow-up, not fixed or closed. Parent-child history is preserved in bd history; .36 is separate from delivery and related only. No new acceptance task. No component bump for this internal tooling/docs/tracker reset.


## nostrc-0cfsg.36 [in_progress] P2 Nonblocking qualification/profile hardening and unrelated bug follow-ups (historical W11)
root: nostrc-0cfsg.36 — Nonblocking qualification/profile hardening and unrelated bug follow-ups (histor
why on sheet: ceremony

**description:** NONBLOCKING FOLLOW-UP under owner delivery reset 2026-10-25 (.39). This issue is not a prerequisite to the three delivery outcomes or W12/default activation. It remains unresolved; no repair, qualification success or history deletion is claimed. Invoked routes must still report failures/refusals honestly and preserve safety. The original scope below is retained as technical/history context; old delivery quotas, benchmark mandates, universal custody/profile parity and conditional W11 cutover requirements are superseded as delivery blockers.

Original scope:
Own source-linked hosted PR19/latest-master root/job/artifact refresh, first blocking failure diagnosis and smallest warranted worker/workflow regressions. Retain dated failures/count only distinct reviewed qualifying PR comparisons and complete successful broad integrations. No synthetic PR, unchanged cold broad retry, cutover/default/protection/publisher/schedule changes; .5 closed finite baseline stays closed. Sibling heartbeat .11 and W12 hooks/AGENTS/TESTING out of scope; JSON-GLib .29 out of scope. Internal CI/tests/docs no component bump unless shipped surface evidence changes assessment. Local commits only; parent lands.

**acceptance_criteria:** Nonblocking follow-up only. Original technical findings/evidence remain unresolved; no delivery acceptance obligation, quotas or universal parity requirement. A future separately scoped repair must retain honest results.

**notes:** Delivery reconciliation 2026-10-25: retained as a nonblocking follow-up, not fixed or closed. Parent-child history is preserved in bd history; .36 is separate from delivery and related only. No new acceptance task. No component bump for this internal tooling/docs/tracker reset.


## nostrc-0cfsg.36.13 [open] P1 P2: Integrate original MDK producer and runtime parity without prepared aliases
root: nostrc-0cfsg.36 — Nonblocking qualification/profile hardening and unrelated bug follow-ups (histor
why on sheet: ceremony

**description:** NONBLOCKING FOLLOW-UP under owner delivery reset 2026-10-25 (.39). This issue is not a prerequisite to the three delivery outcomes or W12/default activation. It remains unresolved; no repair, qualification success or history deletion is claimed. Invoked routes must still report failures/refusals honestly and preserve safety. The original scope below is retained as technical/history context; old delivery quotas, benchmark mandates, universal custody/profile parity and conditional W11 cutover requirements are superseded as delivery blockers.

Original scope:
From master eaa918a0a. Continue original nostrc-0cfsg.8 using exact failed mdk08/mdk011 jobs120653340392/120653340454 root40023343699 and existing integration report. Own scripts/mdk-gate.py, dedicated MDK tests and narrow MDK runtime producer seam only after parent negotiates any shared engine ownership. Implement first concrete source/runtime parity gap. Original08/09 and original-source011 cache proof is not unchanged cold011/selector/native acceptance. No prepared alias, global Docker operations, sanitizer relaxation or cutover.

**acceptance_criteria:** Nonblocking follow-up only. Original technical findings/evidence remain unresolved; no delivery acceptance obligation, quotas or universal parity requirement. A future separately scoped repair must retain honest results.

**notes:** PR24 b43ff6160 landed exact46MDK011 registration/316edge source repair, not producer/lifecycle parity. Testedf5 MDK08 preaudit0gap and postbuild then selected-target freshness refuses (.36.20); MDK011 still running in00:50UTCbounded snapshot. .8/originalcold011/fullmatrix/sanitizer/selector cleanup remain unaccepted. Source/oneboundedreview/finalStatic1261+81 proof retained; no quota increment.
Delivery reconciliation 2026-10-25: retained as a nonblocking follow-up, not fixed or closed. Parent-child history is preserved in bd history; .36 is separate from delivery and related only. No new acceptance task. No component bump for this internal tooling/docs/tracker reset.


## nostrc-0cfsg.36.16 [in_progress] P1 core ASan: repair three legacy exclusions after 45-app ownership enrollment
root: nostrc-0cfsg.36 — Nonblocking qualification/profile hardening and unrelated bug follow-ups (histor
why on sheet: ceremony

**description:** NONBLOCKING FOLLOW-UP under owner delivery reset 2026-10-25 (.39). This issue is not a prerequisite to the three delivery outcomes or W12/default activation. It remains unresolved; no repair, qualification success or history deletion is claimed. Invoked routes must still report failures/refusals honestly and preserve safety. The original scope below is retained as technical/history context; old delivery quotas, benchmark mandates, universal custody/profile parity and conditional W11 cutover requirements are superseded as delivery blockers.

Original scope:
PR23 shadow root 40023343699 core_asan/execute job 120653339923 (requested 0609aa7be0, plan 848efedd, lane-9ebdbf22f9134179, evidence artifact 12531363011, preaudit.json sha256 73cf691c...): 'pre-build input audit failed; original findings retained'. gaps: 48 unclaimed_registration (Grotto signer/* incl. bunker/approval/session-lock/desktop-contract, nostr_signer_webext_*, grotto_*dbus_service_configured, MockRelayUnit, concurrency_subscription_shutdown_asan, grelay_ingress_security, test-bc-blob-store, test_json_envelope) and 291 missing_impact_edge (gnome.seahorse, nip5f, testing.common_inputs, grotto.gui->grotto.daemon, gnome.common, packaging.grotto). Needs exact core.linux.asan membership/edge enrollment with full audits; no omission authority or selected-only audit. Separate from MDK011 enrollment owned by .36.13. Found during nostrc-0cfsg.36.12.

**acceptance_criteria:** Nonblocking follow-up only. Original technical findings/evidence remain unresolved; no delivery acceptance obligation, quotas or universal parity requirement. A future separately scoped repair must retain honest results.

**notes:** PR24 b43ff6160 landed45-app exact ownership; actual testedf5 coreLinuxASan and coreMacASan preaudit now each show ONLY3unclaimed (MockRelayUnit,concurrency_subscription_shutdown_asan,test_json_envelope), no remaining app-edge gap reported. Actual ASan execution still blocked beforeCTest; fix actual bugs, no omission waiver/skip/expectedpass enrollment. Full registration/profile acceptance unmet.
Delivery reconciliation 2026-10-25: retained as a nonblocking follow-up, not fixed or closed. Parent-child history is preserved in bd history; .36 is separate from delivery and related only. No new acceptance task. No component bump for this internal tooling/docs/tracker reset.


## nostrc-0cfsg.36.20 [in_progress] P1 MDK08 and Grotto ASan: diagnose post-build no-work freshness refusal
root: nostrc-0cfsg.36 — Nonblocking qualification/profile hardening and unrelated bug follow-ups (histor
why on sheet: ceremony

**description:** NONBLOCKING FOLLOW-UP under owner delivery reset 2026-10-25 (.39). This issue is not a prerequisite to the three delivery outcomes or W12/default activation. It remains unresolved; no repair, qualification success or history deletion is claimed. Invoked routes must still report failures/refusals honestly and preserve safety. The original scope below is retained as technical/history context; old delivery quotas, benchmark mandates, universal custody/profile parity and conditional W11 cutover requirements are superseded as delivery blockers.

Original scope:
PR24 testedf5d85dec8/headbd0b3b2: MDK08 job120724058804 artifact12541521591 and grottoASan120724058721 artifact12541088596 both preaudit0gaps/passed then RealizationError selected targets are not up to date; build and re-audit before execution. This is next concrete original-MDK producer admission blocker, not proof original image lifecycle ran. Preserve actual build/retained audit/query inputs/outputs.

**acceptance_criteria:** Nonblocking follow-up only. Original technical findings/evidence remain unresolved; no delivery acceptance obligation, quotas or universal parity requirement. A future separately scoped repair must retain honest results.

**notes:** Delivery reconciliation 2026-10-25: retained as a nonblocking follow-up, not fixed or closed. Parent-child history is preserved in bd history; .36 is separate from delivery and related only. No new acceptance task. No component bump for this internal tooling/docs/tracker reset.


## nostrc-0cfsg.36.21 [in_progress] P1 grotto.linux: preserve Xvfb displayfd through selected service custody
root: nostrc-0cfsg.36 — Nonblocking qualification/profile hardening and unrelated bug follow-ups (histor
why on sheet: ceremony

**description:** NONBLOCKING FOLLOW-UP under owner delivery reset 2026-10-25 (.39). This issue is not a prerequisite to the three delivery outcomes or W12/default activation. It remains unresolved; no repair, qualification success or history deletion is claimed. Invoked routes must still report failures/refusals honestly and preserve safety. The original scope below is retained as technical/history context; old delivery quotas, benchmark mandates, universal custody/profile parity and conditional W11 cutover requirements are superseded as delivery blockers.

Original scope:
PR24 testedf5d85dec8/headbd0b3b2 shadowjob120724058749 artifact12541083817: Xvfb fatal Cannot write display number to fd7; private service readiness deadline exceeded, secondary finalizer seal missing. Failure occurs before room-flow, so it does not disprove testenvscrub or establish hosted GUI proof. Trace actual namespace/wrapper/service pipe ownership and exec fd inheritance; retain failures.

**acceptance_criteria:** Nonblocking follow-up only. Original technical findings/evidence remain unresolved; no delivery acceptance obligation, quotas or universal parity requirement. A future separately scoped repair must retain honest results.

**notes:** Delivery reconciliation 2026-10-25: retained as a nonblocking follow-up, not fixed or closed. Parent-child history is preserved in bd history; .36 is separate from delivery and related only. No new acceptance task. No component bump for this internal tooling/docs/tracker reset.


## nostrc-0cfsg.36.22 [in_progress] P1 Groundhog sanitizer: reconcile fresh registration partition mismatch
root: nostrc-0cfsg.36 — Nonblocking qualification/profile hardening and unrelated bug follow-ups (histor
why on sheet: ceremony

**description:** NONBLOCKING FOLLOW-UP under owner delivery reset 2026-10-25 (.39). This issue is not a prerequisite to the three delivery outcomes or W12/default activation. It remains unresolved; no repair, qualification success or history deletion is claimed. Invoked routes must still report failures/refusals honestly and preserve safety. The original scope below is retained as technical/history context; old delivery quotas, benchmark mandates, universal custody/profile parity and conditional W11 cutover requirements are superseded as delivery blockers.

Original scope:
PR24 testedf5d85dec8/headbd0b3b2 shadowjob120724058644 artifact12541511059 fails diagnostic nonmember fresh registration partition differs beforecompleted preaudit. Existing reviewed193 authority must remain exact; this is not permission to renew nonmembers automatically. Use retained export/profile/context/source/tool/partition evidence.

**acceptance_criteria:** Nonblocking follow-up only. Original technical findings/evidence remain unresolved; no delivery acceptance obligation, quotas or universal parity requirement. A future separately scoped repair must retain honest results.

**notes:** Delivery reconciliation 2026-10-25: retained as a nonblocking follow-up, not fixed or closed. Parent-child history is preserved in bd history; .36 is separate from delivery and related only. No new acceptance task. No component bump for this internal tooling/docs/tracker reset.


## nostrc-0cfsg.36.24 [open] P1 Grotto ASan: reconcile 58 physical failure cases into causal repair cells
root: nostrc-0cfsg.36 — Nonblocking qualification/profile hardening and unrelated bug follow-ups (histor
why on sheet: ceremony

**description:** NONBLOCKING FOLLOW-UP under owner delivery reset 2026-10-25 (.39). This issue is not a prerequisite to the three delivery outcomes or W12/default activation. It remains unresolved; no repair, qualification success or history deletion is claimed. Invoked routes must still report failures/refusals honestly and preserve safety. The original scope below is retained as technical/history context; old delivery quotas, benchmark mandates, universal custody/profile parity and conditional W11 cutover requirements are superseded as delivery blockers.

Original scope:
Goal: resolve the newly reached real sanitizer cohort after successful bound freshness, not renew omissions. PR25 tested27fa54a5 shadow40054881374 job120755612941 originalartifact12545341395: pre/post input audit passed, native named-target no-work succeeded, actual 338 CTests ran/zero skips with58 failures. Original results.xml classifies49 LeakSanitizer reports,8 UBSan runtime errors,1 GstPlayer failure. Representative LSan: GoContextCancelTest leaks33 bytes/2 allocations. Representative UB: libgo/src/counter.c:30 accesses struct LongAdder requiring64-byte alignment through a misaligned address. Media: test_nostr_gtk_media /media/player/host-stream, gtk_gst_player_set_mute GST_IS_PLAYER assertion. Full exact58-name set/output and ZIP/source hashes retained in w11-next-batch-20261024/profile-12545341395-summary.json and failure-classes.json. Size L; split named causal cells with literal case accounting, distinct from .36.16 three root-ASan unclaimed exclusions.

**acceptance_criteria:** Nonblocking follow-up only. Original technical findings/evidence remain unresolved; no delivery acceptance obligation, quotas or universal parity requirement. A future separately scoped repair must retain honest results.

**notes:** Delivery reconciliation 2026-10-25: retained as a nonblocking follow-up, not fixed or closed. Parent-child history is preserved in bd history; .36 is separate from delivery and related only. No new acceptance task. No component bump for this internal tooling/docs/tracker reset.


## nostrc-0cfsg.36.28 [open] P1 Libgo Linux/macOS standalone sanitizer profiles: author and verify normal qualification contracts
root: nostrc-0cfsg.36 — Nonblocking qualification/profile hardening and unrelated bug follow-ups (histor
why on sheet: ceremony

**description:** NONBLOCKING FOLLOW-UP under owner delivery reset 2026-10-25 (.39). This issue is not a prerequisite to the three delivery outcomes or W12/default activation. It remains unresolved; no repair, qualification success or history deletion is claimed. Invoked routes must still report failures/refusals honestly and preserve safety. The original scope below is retained as technical/history context; old delivery quotas, benchmark mandates, universal custody/profile parity and conditional W11 cutover requirements are superseded as delivery blockers.

Original scope:
New source-bound H census at2026-10-24T10:13:56Z: PR40072073551 tests1c2bc8eb and manual40072096156 testsaebb6eff; libgo.linux.asan executes but reports no authored normal contract, raw receipt unchanged; libgo.macos.asan skips Linux-only qualification. Both receipts are diagnostic and rejected for normal complete coverage. Read-only tracker search normal contract found no dedicated task. This is not permission to relabel standalone macOS/arm64 libgo ASan as native root.

**acceptance_criteria:** Nonblocking follow-up only. Original technical findings/evidence remain unresolved; no delivery acceptance obligation, quotas or universal parity requirement. A future separately scoped repair must retain honest results.

**notes:** Delivery reconciliation 2026-10-25: retained as a nonblocking follow-up, not fixed or closed. Parent-child history is preserved in bd history; .36 is separate from delivery and related only. No new acceptance task. No component bump for this internal tooling/docs/tracker reset.


## nostrc-0cfsg.36.29 [open] P1 Static policy profile: reconcile authored policy qualification with actual container exit proof
root: nostrc-0cfsg.36 — Nonblocking qualification/profile hardening and unrelated bug follow-ups (histor
why on sheet: ceremony

**description:** NONBLOCKING FOLLOW-UP under owner delivery reset 2026-10-25 (.39). This issue is not a prerequisite to the three delivery outcomes or W12/default activation. It remains unresolved; no repair, qualification success or history deletion is claimed. Invoked routes must still report failures/refusals honestly and preserve safety. The original scope below is retained as technical/history context; old delivery quotas, benchmark mandates, universal custody/profile parity and conditional W11 cutover requirements are superseded as delivery blockers.

Original scope:
H census PR40072073551/tests1c2bc8eb and manual40072096156/testsaebb6eff: static.policy publishes lane_failure_v1 after PolicyError policy container did not physically exit successfully; gate also rejects policy runtime on an unauthored profile. .36.2 owns supported namespace testhost and actual finite DEFAULT/kernel execution; .36.26 owns unchanged20min Static budget. Neither criterion authorizes relabeling regression-container proof as authored native/root profile acceptance. Preserve two distinct failure classes and original receipts.

**acceptance_criteria:** Nonblocking follow-up only. Original technical findings/evidence remain unresolved; no delivery acceptance obligation, quotas or universal parity requirement. A future separately scoped repair must retain honest results.

**notes:** Delivery reconciliation 2026-10-25: retained as a nonblocking follow-up, not fixed or closed. Parent-child history is preserved in bd history; .36 is separate from delivery and related only. No new acceptance task. No component bump for this internal tooling/docs/tracker reset.


## nostrc-0cfsg.36.32 [open] P2 Audit remaining Groundhog accessibility announcements for GTK fallback NULL vfunc
root: nostrc-0cfsg.36 — Nonblocking qualification/profile hardening and unrelated bug follow-ups (histor
why on sheet: ceremony

**description:** NONBLOCKING FOLLOW-UP under owner delivery reset 2026-10-25 (.39). This issue is not a prerequisite to the three delivery outcomes or W12/default activation. It remains unresolved; no repair, qualification success or history deletion is claimed. Invoked routes must still report failures/refusals honestly and preserve safety. The original scope below is retained as technical/history context; old delivery quotas, benchmark mandates, universal custody/profile parity and conditional W11 cutover requirements are superseded as delivery blockers.

Original scope:
During .31 exact named-smoke diagnosis, Gtk4.14.5 GtkTestATContext fallback has no announce vfunc; gtk_accessible_announce on active window jumpsNULL when AT-SPI unavailable. .31 fixes the proven gh-account-ui helper path only. Parent source count atroot1d53 finds27 gtk_accessible_announce calls across Groundhog src, including that one helper, so26 other call sites require classification (not27 additional, and not all proven reachable crashes). Retained E/nostrc-0cfsg-36-31-named-smoke/run-20261025 originalSIGSEGV backtrace and GTK excerpts. No ambient A11Y service requirement or globalA11Ydisable is an acceptable fix.

**acceptance_criteria:** Nonblocking follow-up only. Original technical findings/evidence remain unresolved; no delivery acceptance obligation, quotas or universal parity requirement. A future separately scoped repair must retain honest results.

**notes:** Delivery reconciliation 2026-10-25: retained as a nonblocking follow-up, not fixed or closed. Parent-child history is preserved in bd history; .36 is separate from delivery and related only. No new acceptance task. No component bump for this internal tooling/docs/tracker reset.


## nostrc-0cfsg.8 [open] P2 Complete shared sanitizer configuration and guarded MDK local lifecycle
root: nostrc-0cfsg.36 — Nonblocking qualification/profile hardening and unrelated bug follow-ups (histor
why on sheet: ceremony

**description:** NONBLOCKING FOLLOW-UP under owner delivery reset 2026-10-25 (.39). This issue is not a prerequisite to the three delivery outcomes or W12/default activation. It remains unresolved; no repair, qualification success or history deletion is claimed. Invoked routes must still report failures/refusals honestly and preserve safety. The original scope below is retained as technical/history context; old delivery quotas, benchmark mandates, universal custody/profile parity and conditional W11 cutover requirements are superseded as delivery blockers.

Original scope:
Plan: docs/plans/dependency-aware-testing-ci-2026-10-15.md. Continue .3: own local gate scripts, sanitizer-gate-ci.py, lifecycle helper(s), shell/adaptor tests. Inventory JSON belongs separate lane; workflow/CMake/core modules are read-only. Replace duplicated sanitizer decisions/configuration through real shared profile where parity can be proven, retaining compatibility and fail-closed unsupported shapes. Implement actual fixed-tag MDK08/09 lifecycle locking and content-specific MDK011 image/run identity with owned container cancellation across checkouts. Do not enable new defaults, contact public relays, mutate keychains, globally prune Docker or alter production protocol behavior.

**acceptance_criteria:** Nonblocking follow-up only. Original technical findings/evidence remain unresolved; no delivery acceptance obligation, quotas or universal parity requirement. A future separately scoped repair must retain honest results.

**notes:** Handoff API pending (no core/inventory edits): mdk-gate.py supervisor exports NOSTRC_MDK_CONFIGURE_ARGS JSON (GROUNDHOG_DOCKER wrapper + content MDK011_INTEROP_IMAGE), NOSTRC_MDK_DOCKER/NOSTRC_MDK011_IMAGE; caller must apply overrides and span resolve/configure/build/fixtures/consumers. Sanitizer config --shared-profile ID --inventory FILE requires profile.sanitizer_compatibility GH_SAN_* object; config --json exports workflow-parity source. configure_args, environment and exact ctest_tests membership validated; check-inputs --shared-profile delegates realized backend, no fallback. Linux explicit NOSTRC_SANITIZER_SHARED_PROFILE=ID wires both strict config and audit, but no production profile exists and legacy Ninja tree lacks shared realization, so W7 remains NOT MET. Removed duplicated affected path selector; shared inventory broadens unknown/incomplete coverage. Local fake Docker tests prove 08/09 lock through consumers, waiter/build cancellation, distinct 011 content tags/IDs, partial/missing/mismatched IDs, owned cleanup and retained vectors. Actual native MDK011 existing control CTest ran twice with private D-Bus + throwaway Secret Service + required libsecret/secret-service configure + keychain guards; latest complete command exit0, 5/5 CTests passed, zero skips. Latest evidence /tmp/nostrc-0cfsg8-peer/evidence/0dc79423e32d4c159acea60b326c06c5; image sha256:47d7d707587cb7927b3c1e04c1f33c20b7ad4090da39ae64cccd2a5839ae583e, receipt hash 5e7f28267d50800e359c545603b595cc089e0152a1bee33b028ed9ae0b6ae4ac; one owned container exited0, vectors snapshot hash 521da10cdd423ef9de29aa19defa6764d536d6e554461c717b3ee0aec3343b45. First smoke source build succeeded but outer zsh bookkeeping used read-only status variable; corrected second outer invocation exited0, evidence retained separately. Live 08/09 matrix, ASan/LSan profile parity, backend integration and W11/full rollout NOT MET. One bounded Oracle review was not performed because tool delivered stale docs-only context; no retry. Parent review/merge/push owns landing. Internal tooling no component bump. bd dolt pull fails Error1105 no remote; no tracking files edited.
Focused local commit 479b855ca98e4c075fa6910e03b

**recon pass note:** Shared profile has no production profile; live 08/09 matrix and sanitizer parity remain unaccepted per dump. 479b855ca9 is on master, but completion is explicitly not claimed.


## nostrc-0cfsg.9.1 [in_progress] P1 Admit genuinely owned complete ordinary Go registrations without expanding diagnostic33 authority
root: nostrc-0cfsg.36 — Nonblocking qualification/profile hardening and unrelated bug follow-ups (histor
why on sheet: ceremony

**description:** NONBLOCKING FOLLOW-UP under owner delivery reset 2026-10-25 (.39). This issue is not a prerequisite to the three delivery outcomes or W12/default activation. It remains unresolved; no repair, qualification success or history deletion is claimed. Invoked routes must still report failures/refusals honestly and preserve safety. The original scope below is retained as technical/history context; old delivery quotas, benchmark mandates, universal custody/profile parity and conditional W11 cutover requirements are superseded as delivery blockers.

Original scope:
At master663edcd70 inventory claims NONE of the exact33 Go registrations in groundhog.linux/grotto.linux, although libgo/CMakeLists.txt:725-752 descriptors and supported.libgo/root.asan.libgo/standalone owners exist elsewhere. Existing subset contracts reclassify only unclaimed_registration and require incomplete flags; aggregate selects subset solely by profile and returns complete=false. Need separately reviewed full ownership/admission with actual root-profile source/input/target/prerequisite/fixture/argv/env/W4/timeouts and physical all-phase audit/execution, preserving original narrow diagnostic route/refusals. Do not append names or clear incomplete flags/strip receipts; no silent authority expansion or performance-only omission.

**acceptance_criteria:** Nonblocking follow-up only. Original technical findings/evidence remain unresolved; no delivery acceptance obligation, quotas or universal parity requirement. A future separately scoped repair must retain honest results.

**notes:** Owned finite implementation validated locally: supported.libgo exact33 memberships for groundhog.linux/grotto.linux; pinned full marker and FileAPI structural/source/input/runtime/fixture/prerequisite contract; historical contracts unchanged vs validated active_contracts; strict full receipt validation rejects missing marker, incomplete/old nested authority including backend-only nesting, missing pre/post audits/default/required closure, skipped/failed executions. Added finite before_full_ownership_policy reverse projection for parent historical composition. Final clean ordinary/new+unchanged historical tests 27/27 pass; four static gates and diff --check pass. Actual fresh Linux amd64 EMULATION GCC13/CMake3.28.3/Ninja1.11.1 root Go33 CTest 33/33 both profiles, six W4 envs exact, full registration exports 422/461 graph/structural fixture matched. No native hardware (one SSH timeout), no full actual default/profile audits/execution or hosted/W11 acceptance. One bounded Oracle review, both P1s fixed; failed attempts/full suite retained (797 tests:6fail/102error/50skip;100 errors historical supported.libgo census,1 source enrollment,1 fixed regression;3 failures PYTHONPATH producer refusals,3 parent historical composition). Parent C/I must apply interface/core patch and source enrollment/projection. Task remains in_progress until parent full evidence. No bump internal test metadata only; no libgo/CMake/product code changed; local commit only, no push.
Delivery reconciliation 2026-10-25: retained as a nonblocking follow-up, not fixed or closed. Parent-child history is preserved in bd history; .36 is separate from delivery and related only. No new acceptance task. No component bump for this internal tooling/docs/tracker reset.


## nostrc-0xd3 [open] P1 Wave 4 #23: live smoke lab — aarch64 -Werror clean + real end-to-end login
root: nostrc-0xd3 — Wave 4 #23: live smoke lab — aarch64 -Werror clean + real end-to-end login
why on sheet: ceremony

**description:** Final gate for the four-track plan (docs/plans/gnome-integration-and-samba-server-2026-09-25.md item #23). End-to-end smoke on bizarro@192.168.64.3 (aarch64, Ubuntu 24.04):

Acceptance matrix:
  1. Full cmake build with -DCMAKE_C_FLAGS='-Werror' + all Wave 4 features enabled. All targets compile clean.
  2. Full ctest run — everything that Passed pre-Wave-4 still passes; new tests (test_publish_rollback, test_signer_dbus_contract, test_relay_sync, test_bind_iface, test_nss_qualified_names, etc.) all green.
  3. scripts/check-authd-dep-purity.sh against installed artifacts — green (no hanami / porthome-consumer / nip55l-client / FUSE symbols in nostr-authd or pam_nostr.so).
  4. Real end-to-end login:
       - Provision a nostr-homed user via nostrctl (or manually via nostr-authd).
       - GDM session-init: PAM authenticates against nostr-authd.
       - Auto-mount portable home (nostr-home-sync + nostr-home-fuse).
       - Session bus brings up: gnostr-signer-daemon + nostr-dav + nostrc-session-relay.socket + nostr-notify.
       - Publish a test event via nostr-dav; verify it round-trips through the session relay to a real relay (wss://relay.sharegap.net).
       - Verify NIP-17 opaque DM notification arrives when a peer sends one.
       - Verify Samba client mount + write + read completes.
       - Logout: session teardown fires pam_sm_close_session; per-user services stop; portable home unmounts; smb ledger cleared.

Lab: bizarro@192.168.64.3 exclusively (do NOT touch gnome-dev — maintainer's live rig).

Blockers:
  - Wave 4 #22c-a Debian installed-unit acceptance MUST land first (validates the shipped .debs boot cleanly).
  - Wave 4 #16b re-run SHOULD land first (validates the samba-server fix flows into the shipped stack).

Deliverable: docs/reviews/wave4-live-smoke-2026-09-<date>.md with full transcripts + closing verdict.

If any step fails: file follow-up bead + halt; do NOT declare Wave 4 complete.

**notes:** AMBER 2026-09-26 (docs/reviews/wave4-23-live-smoke-lab-2026-09-26.md, commit d8497414). Wave-4 shipping-code closure GREEN across the board (steps 1/3/4e/4f/4h). Full interactive-login E2E blocked on 4 pre-existing P2 enrollment defects: nostrc-9yrr (seed→show visibility), nostrc-u7su (first-boot reconcile refusal), nostrc-hfks (authd/smbd 0700 vs 0755 conflict), nostrc-y4ye (libnip34 missing). Bead stays open pending those four; not a Wave-4 regression.

**recon pass note:** Live login E2E remains blocked by four enrollment defects; d84974141a records partial, not final, acceptance. nostrc-9yrr/u7su/hfks/y4ye cited in dump.


## nostrc-1cx [open] P2 Signet SIG live relay verification ready
root: nostrc-1cx — Signet SIG live relay verification ready
why on sheet: ceremony

**description:** Code-side SIG acceptance verification completed. AC1 grep: agent-facing Go SDK has no nsec/private-key literals; example configs only contain Signet custody/operator env placeholders. AC2 code-ready: signetclient SignEvent test publishes NIP-46 sign_event and waits for kind 24133 response; signetd subscribes to 25910 and NIP-46. AC3 code-ready: sign_event path emits kind 4903 audit publish; mgmt provision/revoke/rotate emit kind 4903. Awaiting infra live deploy verification: signed test event present on relay.sharegap.net with valid agent pubkey signature, and matching 4903 audit event present.

**notes:** W4 disposable procedure evidence on7f2aeaec default runtime digest98b163ac...: nos.lol-only after supported INI/SIGHUP workaround passed unmodified reference-client pair/sign/deny/client-process-reconnect/revoke and homed_broker_login_nip46_live1/1 (5.39s) via workstation-local SSH egress. Two-relay management admission defect nostrc-5xqun remains open; full image test stage failed nostrc-onloi. Do not treat this as release-image acceptance. Final report docs/reviews/signet-rc1-droplet-drill-2026-11-07.md.


## nostrc-1r5d.1 [open] P0 [E-A] Independently review A identity, migration, NSS, and local-home implementation
root: nostrc-1r5d — [E] Independent A-D reviews and combined cross-product release acceptance
why on sheet: ceremony

**description:** Size: M. Reviewer must be independent of A implementation. After A1-A4 code/unit children close, inspect current diff and ownership boundaries, trace every authority writer and NSS/home/migration path, rerun focused portable tests, sanitizer/crash tests and review security negatives. Review may start before A5 lab acceptance and must record missing lab evidence, but cannot close until A5 passes. Exclude A-R1/A-R2 from release verdict while reporting their status.

**design:** Depends directly on A1-A4 implementation children, never A epic closure. Lab gaps keep review open rather than fabricating acceptance.

**acceptance_criteria:** Close only with file:line findings/dispositions, exact commands/results, confirmed immutable ownership/sole-writer/read-only NSS/no-takeover/no-recursive-chown behavior, ABI/version assessment, A5 real Linux getent/id/home/crash evidence, and no unresolved security/correctness findings. Plans, child notes, successful compilation, container-only evidence or implementer self-review are insufficient.


## nostrc-1r5d.2 [open] P0 [E-B] Independently review B broker, proof, local vault, PAM, and desktop UX
root: nostrc-1r5d — [E] Independent A-D reviews and combined cross-product release acceptance
why on sheet: ceremony

**description:** Size: M. Independent security/Linux reviewer. After B1-B5 code/unit children close, inspect current code/diff, threat boundary, ACL matrix, transaction lifetime, challenge verification, vault/secret paths, PAM mappings/conversation cleanup, session receipts, worker sandbox and standard GDM UX. Rerun protocol fuzz/negative/sanitizer/unit/integration tests. Review may record D0/B6 gaps but cannot close without B6.

**design:** Depends directly on B1-B5 implementation children, never B epic closure. B6 installed lab evidence is a closure requirement, not a start dependency.

**acceptance_criteria:** Close only with file:line findings/dispositions, exact gates, zero negative proof acceptance, cancellation timing/resource evidence, secret-canary scope accurately limited to project-owned memory, no cache-only/fallback auth, real GDM login and fresh lock/unlock for both providers, console recovery, and version/packaging impacts. Synthetic PAM, fake signature, mock-only signer, docs or implementer attestation do not pass.


## nostrc-1r5d.3 [open] P0 [E-C] Independently review C NIP-46 core hardening and external provider
root: nostrc-1r5d — [E] Independent A-D reviews and combined cross-product release acceptance
why on sheet: ceremony

**description:** Size: M. Independent Nostr protocol/security reviewer. After C1-C5 code/unit children close, audit every caller and ownership transition, compatibility wrappers, token/key separation, deadlines/cancel, relay state callbacks, subscription-before-publish, response admission/correlation, GLib teardown and external provider binding. Rerun focused lifecycle/relay/admission tests and sanitizers. Review may note missing C6 lab/client evidence but stays open until C6.

**design:** Depends directly on C1-C5 implementation children, never C epic closure. C6 real-client acceptance is required for closure.

**acceptance_criteria:** Close only with exact caller inventory verification, file:line findings/dispositions, current-code race/negative evidence, no leaks/UAF/double-free, old API compatibility, correct equal/different key-role handling, explicit nostrc-4cp overlap disposition, and at least one pinned named real signer completing pre-login approval with required observations. Closed GNostr issues, mocks, repository bunker placeholder, docs or implementation notes do not certify.

**notes:** 2026-11-07: signet scope (NIP-46 core hardening in signetd: pairing-before-policy, deny precedence, writer fence, replay bounds, OK/AUTH generation scoping, encrypted custody) independently reviewed in docs/reviews/signet-rc1-independent-review-2026-11-06.md for signet-v0.8.0-rc.1 — no Critical/High. The external pre-login provider (desktop) half of this bead was NOT in that review's scope; bead stays open for it.


## nostrc-1r5d.4 [open] P0 [E-D] Independently review D Samba, domain, packaging, version, activation, and rollback implementation
root: nostrc-1r5d — [E] Independent A-D reviews and combined cross-product release acceptance
why on sheet: ceremony

**description:** Size: L. Independent Samba/release/security reviewer. After D implementation children close, audit the explicit D1 decision, Phase 0b evidence, HTTPS/privileged split, proof revalidation, issuance/store erasure model, passdb/account reconciliation, dedicated service lifecycle, desktop client, winbind profile, root/build/version changes, package manifests and rollback. Review can start before final client/domain lab acceptance and must record gaps; it cannot close until D7-accept, D8-accept and D10 evidence exist.

**design:** Depends directly on D5-D9 implementation children and not D epic closure. D7-accept, D8-accept and D10 are closure evidence, avoiding a dependency cycle.

**acceptance_criteria:** Close only with file:line/command evidence, no password/secret leakage, no account/SID takeover, crash-safe disable/reissue, old credential/replay negatives, actual Explorer and GNOME Files, actual joined-host GDM/winbind/cache/home tests, dedicated-instance revocation semantics, CMake/Meson parity, auth-required/no-FUSE packages, exact 0.2.0/manifest decisions, safe activation/rollback and no required skips. Proposed contract without explicit approval, docs, CLI help or container-only tests cannot pass.


## nostrc-1r5d.5 [open] P0 [E-final] Perform combined cross-product security, interoperability, and release go/no-go review
root: nostrc-1r5d — [E] Independent A-D reviews and combined cross-product release acceptance
why on sheet: ceremony

**description:** Size: L. Final independent release reviewer, distinct from A-D owners and ideally distinct from bucket reviewers. Consume accepted E-A through E-D reviews and D10 installed evidence; rerun representative high-risk positive/negative/cross-route cases on pinned clean snapshots; verify evidence completeness, incident procedures, unsupported claims and version/release state. This is the only combined go/no-go review and does not implement fixes.

**design:** Depends on E-A/B/C/D and D10, never on A-D epic closure. Any failed mandatory pillar yields NO-GO and remains open; do not narrow scope.

**acceptance_criteria:** Close only after both local and named external signing providers, ordinary local homes, standalone password-mediated SMB on Explorer/GNOME Files, conventional winbind domain GDM login, lock/unlock, break-glass, migration, disable/revoke/crash/rollback, CMake/Meson installs and security negatives all pass with zero required skips. Confirm no Nostr-to-Kerberos/passwordless claim, no custom GDM patch, no roaming evidence substitution, no unapproved SMB contract, no release/tag column update without tag, and no unresolved high/critical finding. Record exact versions/commands, reviewer identities, evidence paths, residual limitations and explicit GO/NO-GO.


## nostrc-27hpk [open] P3 Add two-instance Groundhog poll UI acceptance flow
root: nostrc-27hpk — Add two-instance Groundhog poll UI acceptance flow
why on sheet: ceremony

**description:** Exercise creation and vote of NIP-88 polls through two running Groundhog instances, confirming the sender card, recipient card, vote aggregation, and absence of a response bubble across MLS, NIP-17, and NIP-29. Current nostrc-l1kn6.2 adds deterministic transport/model/UI regressions; the existing two-instance acceptance suite passes but does not yet drive poll interactions.


## nostrc-2zcw9 [in_progress] P2 Groundhog seeded GUI teardown intermittently refs a finalized object
root: nostrc-2zcw9 — Groundhog seeded GUI teardown intermittently refs a finalized object
why on sheet: recon-decision

**description:** Verified hosted failure in run 40621104121 job 122605973301, step Stress GUI lifetime callbacks with deterministic completion jitter. Main CTest 125/125 passed; seed 20261004 and17 passed, seed29 groundhog-mls-ui-gui /new-group-format-changed aborted with GLib-GObject FATAL-CRITICAL object_ref !object_already_finalized. Groundhog, its inputs and workflow are byte-identical from last green e2025a154 through master332380e64. Master40626721861 and branch40625743923 Groundhog pass. Original scripts/test-groundhog-gui-lifetimes.sh build 2 passes all three seeds in nostrc-linux-ci:arm64. Ten full GUI GDB seed29 runs did not reproduce. Keep guards, seeds, tests and fatal criticals intact; identify ownership bug with a real stack/reproducer, do not retry-to-green. Related triage nostrc-9jgcs.

**notes:** Diagnostics merged 76dce7328 (a97904869: core dumps -> gdb bt full on failed stress seed, evidence artifact). Hosted run 40663151054 symbolized stack: GTK 4.14.5 icon-theme cache thread race — loader worker drops last ref of an evicted icon while main thread (holding the cache lock) re-refs the same dying icon during GtkImage style lookup; matches upstream GTK #8286 (still unguarded in 4.16/4.18/main). Reproduced via groundhog-conversation-menu-gui seed 29 under mixed stress load; original mls-ui abort lacked a stack. Not a groundhog object-lifetime bug. Awaiting owner decision: report to GTK #8286 / propose fix (public), test-side mitigation, or accept as upstream flake.

**recon pass note:** Diagnostics locate GTK icon-theme cache race/upstream #8286, not Groundhog ownership; owner must choose upstream report, mitigation, or acceptance (76dce7328c).


## nostrc-3ajb [open] P2 libmarmot: follow MDK 0.11 upgrade_group_capabilities Commits in adopted groups
root: nostrc-3ajb — libmarmot: follow MDK 0.11 upgrade_group_capabilities Commits in adopted groups
why on sheet: ceremony

**description:** Found in W25 slice M (nostrc-8ndz). MDK 0.11's admin-only upgrade_group_capabilities() (cgka-engine upgrade.rs) commits a GroupContextExtensions proposal in a current-profile group that adds upgradeable MLS primitives (e.g. SelfRemove 0x000a) to RequiredCapabilities, keeping app_data_dictionary byte-for-byte (validate_app_component_integrity_for_staged_commit), possibly with an AppDataUpdate of app_components. libmarmot's adopted_commit_authorize() (commits.c) refuses every GCE in an adopted group (sum->gce_count, and any required_capabilities change, MARMOT_ERR_UNSUPPORTED), so Groundhog shows such an admin Commit as change-refused/unfollowable and drops out of the group. Accept exactly MDK's shape: admin committer, required_capabilities only grows by types every leaf supports, dictionary unchanged except through the Commit's AppDataUpdates. commits.c is slice N's file in W25; do it after. Add an MDK 0.11 harness case (driver command for upgrade_group_capabilities on an engine-default group, which does not require SelfRemove).


## nostrc-3y2j [open] P3 Groundhog check_privacy: attachment downloads only from a user action
root: nostrc-3y2j — Groundhog check_privacy: attachment downloads only from a user action
why on sheet: quickwin-decision

**description:** G21 (nostrc-qp24.39) makes gh_attachment_download_async / gh_blossom_client_download_async the only way a kind-15 file is fetched and documents them as the user's explicit Download (charter PD-2, AT-7). AT-7 is tested dynamically (no GET until download; test-groundhog-blossom, test-groundhog-privacy-e2e, conversation-view file-message). Add a static tests/check_privacy.py rule (with a --self-test mutation fixture) that allows those calls only in src/media/ and the G22 attachment card's activation handler (src/ui/gh-attachment-card.c), so no future receive, render, notification or prefetch path can download on its own.

**quick-win pass note:** Older Download-only rule conflicts with current load-remote-images behavior.


## nostrc-4v2n [open] P3 libnostr: COUNT serializer conflates NIP-45 request and response
root: nostrc-4v2n — libnostr: COUNT serializer conflates NIP-45 request and response
why on sheet: quickwin-decision

**description:** Found while auditing nostr_envelope_serialize_compact() for nostrc-ptwq. The COUNT branch always writes {"count":N} and then any filters, so a client request serializes as ["COUNT","sid",{"count":0},{filter}...]; NIP-45 requests are ["COUNT",sid,filter...] and only relay answers carry {"count":N}. It round-trips through libnostr's own parser (which detects the count object), but a relay may read {"count":0} as a filter. libnostr's subscription.c builds its COUNT request by hand, so only direct callers of the envelope serializer are affected (none in-tree today). Decide how the envelope distinguishes request from answer (e.g. omit the count object when filters are present), keeping the ABI, and extend tests/test_envelope.c. PATCH or MINOR per AGENTS.md.

**quick-win pass note:** Needs an ABI-compatible representation for COUNT requests versus responses, including empty-filter requests


## nostrc-7pp6g [open] P2 Grotto Linux ASan+LSan: fixture/application and remaining GUI exit leaks outside allocator fix
root: nostrc-7pp6g — Grotto Linux ASan+LSan: fixture/application and remaining GUI exit leaks outside
why on sheet: ceremony

**description:** Observed while verifying nostrc-l4quw / nostrc-w8lf at scoped commit 8f8112334 against base bfa706cdb. No remediation or suppressions in allocator task. These files are unchanged by that commit; this is executed leak evidence, not a claim that a complete baseline comparison was run.

Environment/command: Ubuntu 24.04 arm64 nostrc-linux-ci:arm64 image 3d1c8f2383c7 (current linux-ci.Dockerfile xdotool dependency installed in task container), GCC, GNOSTR_ENABLE_ASAN=ON GNOSTR_ENABLE_UBSAN=ON, ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1. dbus-run-session -- xvfb-run -a -s '-screen 0 1280x800x24' ctest --test-dir /work/build -j1 -R '^(signer/|nip55l_|nostr_signer_webext_host_)' --no-tests=error --output-on-failure. 57 total, 48 pass, 9 fail, zero skipped; secure-mem/social-recovery/crypto/onboarding/bunker pass without alignment diagnostics.

Compared with nostrc-ydtdf: that bead covers only upstream Pango/fontconfig font-cache paths (match_in_thread, pango_fc_font_map_load_fontset, FcParsePattern). signer/qr-scanner's 320-byte/3-allocation report matches FcParsePattern and is covered there. Font-cache portions of the GUI failures below overlap that existing bead. Do not treat it as authority to suppress application/fixture/GSK/GVariant allocations or arbitrary library modules.

Reports not fully covered by nostrc-ydtdf (test -> leaking frame summary):
- nostr_signer_webext_host_webln: 7090 bytes / 1 allocation, g_strnfill -> test_bolt11_shape, apps/grotto/native-host/tests/test_nm_webln.c:124.
- signer/ui: Fontconfig cache reports plus test-owned g_strdup -> mock_backup_dialog_set_account at apps/grotto/tests/test-ui.c:1983 -> test_backup_dialog_export_button_state:2050; additional GTK object stacks need ownership attribution.
- signer/approval-dialog: Fontconfig paths overlap ydtdf; additional g_type_create_instance, gsk_text_node_new and g_rc_box_alloc_full reports have no application frame in the captured allocation stacks. Ownership not established here.
- signer/profile-guard: 61 bytes / 2 allocations, g_error_allocate / g_error_copy -> g_bus_get_sync -> daemon_store_key at apps/grotto/src/secret_store.c:236 -> t

**recon pass note:** Leaks outside the allocator fix remain, including test-owned and application frames; 8f8112334b does not remediate them.


## nostrc-9n2n9 [open] P1 GTK 4.14.5 loses deferred-focus references during adaptive layout transitions
root: nostrc-9n2n9 — GTK 4.14.5 loses deferred-focus references during adaptive layout transitions
why on sheet: ceremony, recon-decision

**description:** Ubuntu 24.04 stock GTK 4.14.5+ds-0ubuntu0.10 overwrites owned move_focus_widget references during hide/reparent transitions. Upstream a6e1c8a57e523fcf734d5b81a5e1d49c70457f4b (GTK work item 8059 / MR 9896) is first fixed in 4.23.1. Owner rejected patched GTK. Initial G10 focus clearing in 3f80ac819 was corrected after independent review: 5ef33513c on origin/grotto/g10-home-ia weakly preserves focus before actual transitions on affected GTK, restores a surviving control or sensible visible content/sidebar/lock destination after remap, and leaves fixed GTK untouched. No-op navigation does not clear focus. Strict finalisation/private-bus assertions stay unconditional; stock 4.14.5 layout x3 and full Linux gate pass, fixed 4.24.1 native layout passes. No option B or GTK patch shipped. Product unblocked. This issue remains open ONLY for an authenticated Ubuntu Launchpad/SRU report: public API searches found no matching bug; session has no authenticated filing capability and owner was asked for submission/reference. Filing draft/target and upstream URL are in notes. Do not invent a Launchpad ID or attach unrelated GtkGLArea bug 2169936.

**notes:** Source-level counterfactual proof: built official GNOME gtk-4.14.5 tarball in /work/gtk-focus-install with ONLY upstream a6e1c8a57e523fcf734d5b81a5e1d49c70457f4b patch; no system/developer GTK replacement, no production Grotto workaround. Dynamic linker verified patched libgtk-4.so.1 path. Strict real-template UI test (all 6 pages, editor, GtkApplication and private bus released) passes 3 independent CTest invocations with fixture reset. Focused clients/activity/approval-integration/identity-management/onboarding/identity-model/home-model/blueprint-drift/desktop-contract + fixture: 10/10 pass. A test harness issue was separately corrected: GtkApplication now runs actual activation/shutdown lifecycle; dialog interactions wait for its own mapped GDK frames and closed state, not sleeps. G12 Ubuntu installed acceptance needs the same dependency fix, not just CI-image backport.
Final counterfactual verified against the exact Ubuntu source gtk4 4.14.5+ds-0ubuntu0.10 with all downstream patches preserved and ONLY GNOME a6e1c8a57e523fcf734d5b81a5e1d49c70457f4b added. Reproduced stock non-debug GTK configuration (stock and backport both lack debug-only allocation-warning strings); Grotto builds/test assertions/strict bus and page finalisation checks unchanged. All 548 native smoke selections plus separately serial perf test pass, no reruns, /tmp/g10-linux-ubuntu-releaseproof-full.log. Earlier diagnostic debug GTK builds failed eight allocation checks absent from stock Ubuntu and are not acceptance gates. Backport remains only isolated /work/gtk-ubuntu-focus-install in Docker volume nostrc-grotto-g10-linux; no system GTK or tracked image was changed. Native stock scripts/linux-gate.sh still fails only signer/ui-layout out of 548, including isolated retry. Owner decision needed to carry this source fix in Linux gate/CI and G12 installed Ubuntu packaging.
Owner decision 2026-10-14: do not ship patched GTK; stock Ubuntu 24.04 GTK 4.14.5 remains floor. Option A implemented in production signer-window.c, 19 added lines including documentation: runtime-gated below GTK 4.23.1 (verified 4.23.0 affected, 4.23.1 fixed in upstream tags), clear window focus before actual adaptive bre

**recon pass note:** Product workaround landed, but only remaining scope is authenticated Ubuntu Launchpad/SRU report; owner must submit or retire that gate (5ef33513c9).


## nostrc-ach4 [open] P2 Verify voice microphone permission on native desktop builds
root: nostrc-ach4 — Verify voice microphone permission on native desktop builds
why on sheet: ceremony

**description:** Manual hardware QA for W27 voice: on macOS and a supported Linux sandbox/Flatpak, start a recording with a real microphone and verify the platform capture permission prompt or policy denial is surfaced as an actionable voice-unavailable error. Also verify denied permission leaves no plaintext recording in the private cache. There is no app-callable XDG microphone portal; Groundhog uses the platform audio source/policy as documented in privacy charter §6.1. Automated tests cover missing plugins and recording privacy but cannot exercise host permission dialogs.

**acceptance_criteria:** Record/deny cases documented on both native platforms, permission errors remain non-crashing and honest, and cache canary scan finds no retained voice plaintext after denial.


## nostrc-b0hm [open] P4 Charter 4.3: MLS kind-445 publishes use per-publish Tor isolation, not acct/mls/<hash> (review I1)
root: nostrc-b0hm — Charter 4.3: MLS kind-445 publishes use per-publish Tor isolation, not acct/mls/
why on sheet: ceremony

**description:** docs/reviews/groundhog-w20-mls-service-review-2026-09-29.md (c01fdd01) I1: Commits and sends go through GhRelayPublish with its random per-publish isolation label; only the subscription uses the per-group label. Stricter (no linkage), so fine: amend the charter row or add a comment.


## nostrc-cr0s [open] P3 Wave 4 #22c-b: Fedora installed-unit acceptance in Fedora VM
root: nostrc-cr0s — Wave 4 #22c-b: Fedora installed-unit acceptance in Fedora VM
why on sheet: ceremony

**description:** Fedora arm of Wave 4 #22c. Blocked: no Fedora build+install VM on the lab (only Ubuntu 24.04 aarch64 available at 192.168.64.3).

Acceptance matrix (once a Fedora aarch64 VM is provisioned):
  1. rpmbuild -bs against packaging/rpm/nostr-login.spec + released tarball — SRPM clean.
  2. mock -r fedora-40-aarch64 rebuild of the SRPM — succeeds.
  3. rpmlint on each output rpm — clean or documented waivers.
  4. dnf install each new subpackage (nostrc-samba-server, nostr-dav, nostrc-session-relay, nostr-notify, nostrc-relayd) — resolves.
  5. Same 7-step unit-boot + dep-purity + purge matrix as #22c-a.
  6. selinux: run in enforcing; document any denials that need policy amendments.

Provisioning options:
  a. Fedora 40 aarch64 QEMU VM on the same host as 192.168.64.3.
  b. mock chroot from an Ubuntu host (needs mock + rpm packaging tooling).
  c. Container-based build in podman/buildah with fedora:40 image + dnf install.

Depends on: #22c-a (Debian) landing GREEN first so both arms confirm the same source-tree.

Runtime code changes are NOT expected — this is packaging acceptance only.


## nostrc-f12v2.8 [open] P2 settle: qualify remaining worlds, comparison histories and explorers
root: nostrc-f12v2 — Tier A4 — rekey machine, MMP metrics, probes, multipath paths, settlement
why on sheet: ceremony

**description:** Remaining qualification at upstream 64f5b4d482cfe14abad108ffc2d92128f7658311: deterministic transport/world and Party/starts/shadow infrastructure; one-node Drive plus original cmp named histories; composed joint oracle/scheduler/explorers; current-node legacy simulations/regressions; alternative candidate policies and their guard sweeps; the 53 guards that belong only to those unported harnesses; C-equivalent structural/source-fence checks or explicit language-specific exclusions. libfips-core/tests/SETTLE.md inventories all 369 upstream test functions: 167 ported, 17 covered-by, 185 not ported with exact reasons. The full 147-name Rust meta-sweep and full convergence/node/world equivalence are not claimed by the implemented 92-site C core mutation sweep. IndexStale is structurally inapplicable (derived C index), not a pending no-op switch. Node/fipsd handler wiring stays in its separately tracked D1 follow-up. Retain this bead for the explicitly unported explorer/comparison qualification, not production core implementation.


## nostrc-f3vx [open] P3 Groundhog attachments: exercise Save As through a real Save dialog/portal in CI
root: nostrc-f3vx — Groundhog attachments: exercise Save As through a real Save dialog/portal in CI
why on sheet: ceremony

**description:** G22 (nostrc-qp24.40) tests Save As (the plaintext exported only on the user's action, only to the chosen file) through gh_attachment_ui_set_save_target(), a test seam that stands in for GtkFileDialog. The GtkFileDialog/portal path itself (gtk_file_dialog_save -> g_file_replace_contents_async) and the toast's Open (GtkFileLauncher) run only manually. Add a CI case under xdg-desktop-portal (or GTK's in-process GtkFileChooserDialog fallback with GTK_USE_PORTAL=0) that drives the real dialog to a path in the test root and asserts the file and that nothing else was written (no transient files, AT-5); record an Orca pass of the card and the send sheet (UX-10).


## nostrc-fi7v8 [open] P1 Groundhog .deb shares its package name with Ubuntu's groundhog game
root: nostrc-fi7v8 — Groundhog .deb shares its package name with Ubuntu's groundhog game
why on sheet: quickwin-decision

**description:** packaging/debian-desktop/control builds binary package 'groundhog' at 0.12.1~alphaN. Ubuntu universe already ships an unrelated package named groundhog ("simple logic game"): 1.4-11build2 in noble (24.04, seen installed on the arm64 test VM) and 1.4-11.1 in resolute (26.04, apt-cache madison in ubuntu:26.04). Version 1.4 sorts above 0.12.1, so with universe enabled apt treats the game as an upgrade: apt upgrade can replace an installed Groundhog with the game, and apt install groundhog installs the game. Debian may carry the same name. Choose a non-colliding binary package name (with transitional handling for existing 0.12.x installs) or another approach that keeps archive packages from superseding it, and check the rpm (Name: groundhog), Arch and Flatpak names for similar distro collisions. Interim user workaround: apt-mark hold groundhog.

**quick-win pass note:** Owner must choose package name and migration policy.


## nostrc-gyogu [open] P2 Legacy selected runner: verify provisioned signer CTest integration on native Linux
root: nostrc-gyogu — Legacy selected runner: verify provisioned signer CTest integration on native Li
why on sheet: ceremony

**description:** The new scripts/test_selection_legacy.py operational runner reuses tests/runtime/test_provisioned_nip5f.py plus signer_resource_delivery, preserving explicit approval, actual caller fingerprints, isolated Secret Service, pidfd cleanup, input identity checks and token exposure scan. This macOS delivery run has unit-composition proof for the new seam, not a real Linux signer run. Run a focused Linux core.linux selected test_nip5f_tcp plan and retain real fixture/readiness/approval/cleanup evidence; exercise interrupted cleanup too. This is a bounded platform test gap, not a W11/full-profile/custody-completeness acceptance expansion. Do not treat mocks or diagnostic receipts as live proof.


## nostrc-gz960 [open] P3 BLE acceptance: real Mac<->Linux L2CAP link between fipsd (BlueZ) and fipsd (CoreBluetooth agent), and each against the Rust daemon
root: nostrc-gz960 — BLE acceptance: real Mac<->Linux L2CAP link between fipsd (BlueZ) and fipsd (Cor
why on sheet: ceremony

**description:** Why: gfi8h.6 acceptance is 'Mac<->Linux BLE link with the Rust daemon on either side'. Both backends are merged (BlueZ gfi8h.6.2: verified C<->C and C<->Rust over BlueZ virtual controllers; CoreBluetooth gfi8h.6.3: verified agent radio smoke on this Mac's BCM4388), but no Linux host with a real Bluetooth adapter is available (the UTM VM has none; USB BT passthrough not configured). What: on a Linux machine with a real BLE adapter (or a USB BT dongle passed through to the VM), run fipsd(BlueZ) <-> fipsd(CoreBluetooth agent on the Mac) and each against the pinned Rust daemon: discovery -> PSM (GATT on macOS) -> L2CAP -> IK -> XK -> datagrams, both directions; record timings. Acceptance: all four pairings link.


## nostrc-h10m.8 [in_progress] P3 Phase 4 exit criterion: week-long GNOME session with lazy ~/Archive overlay
root: nostrc-h10m — [E-portable-home] Portable $HOME from relays + Blossom (home-from-relay)
why on sheet: ceremony

**description:** docs/designs/home-from-relay.md Phase 4 exit: 'a GNOME session runs a week with a lazy ~/Archive'. Current evidence (docs/reviews/porthome-fuse-live-2026-09-24.md) is a read-only $HOME/Portable overlay live check, not the soak.

**acceptance_criteria:** Recorded week-long soak run (real GNOME session, lazy ~/Archive) with findings; any defects filed.

**notes:** 2026-10-28: prerequisites done — nostrc-klwqq (syncd personal-home pull/subscription, merged 3aee9f3b0) and nostrc-h10m.9/.11 (first-login provisioning end to end, merged 1601ca241). Only remaining item: the owner's 604800 s real GNOME session with lazy ~/Archive per docs/testing/porthome-lazy-archive-soak.md, retaining its reports/logs.

**recon pass note:** Prerequisites landed (1601ca2410, 3aee9f3b0f); required 604800-second real GNOME ~/Archive soak and reports remain.


## nostrc-ho1z [open] P3 Groundhog: an invitation is listed although accepting it is certain to fail (Welcome tree with an unproven leaf)
root: nostrc-ho1z — Groundhog: an invitation is listed although accepting it is certain to fail (Wel
why on sheet: quickwin-decision

**description:** W23 MDK interop (nostrc-7gx7), case mdk-group-unproven-member-default. libmarmot's Welcome preview (marmot_process_welcome) does not open the ratchet tree, so an MDK 0.8 group with a second MDK member is listed as an invitation; only Accept fails, with NEEDS_UPDATE and honest copy, and since libmarmot 0.11.0 it then leaves the list. Better: judge the tree at preview (the GroupSecrets and GroupInfo open with our KeyPackage key, as accept does) and record the refusal before the user sees an invitation, or list it with 'Someone in this group uses an app that can't prove their account yet'.

**quick-win pass note:** Choose early rejection versus a visibly unsupported invitation for legacy groups


## nostrc-it0y [open] P2 Groundhog onboarding: turn notifications-enabled on with background delivery (PD-9)
root: nostrc-it0y — Groundhog onboarding: turn notifications-enabled on with background delivery (PD
why on sheet: quickwin-decision

**description:** Charter PD-9/§7.11: notifications-enabled (default false) becomes true once onboarding chooses background delivery. G16 (GhNotifier, nostrc-qp24.34) consumes the key, but G14 onboarding (gh-onboarding-view.c) never sets it, so notifications stay off until the user finds Preferences. Set it with the explicit run-in-background choice (and leave it alone otherwise); add an onboarding test assertion.

**quick-win pass note:** Decide current background-flow integration versus adding an onboarding choice.


## nostrc-izss [open] P3 libmarmot: duplicate Welcome (already a member) opened with a single-use KeyPackage leaves its init key
root: nostrc-izss — libmarmot: duplicate Welcome (already a member) opened with a single-use KeyPack
why on sheet: quickwin-decision

**description:** accept_welcome_internal() retires a Welcome for a group already joined (MARMOT_ERR_WELCOME_ALREADY_ACCEPTED) without calling marmot_kp_lifecycle_consumed(). If that duplicate was encrypted to a different, non-last-resort KeyPackage of ours (decrypted successfully), its init key stays until the next confirmed replacement or its Lifetime. libmarmot only publishes last-resort KeyPackages, so no current producer is affected. Decide whether a decrypted duplicate counts as 'successful Welcome processing' (foundation/key-packages.md) and, if so, call consumed() in that path inside the kept transaction, with a test.

**quick-win pass note:** Decide whether decrypted duplicates consume single-use KeyPackages


## nostrc-jvhff [open] P3 Concurrency-audit review: residual low-severity items (libgo/libnostr)
root: nostrc-jvhff — Concurrency-audit review: residual low-severity items (libgo/libnostr)
why on sheet: ceremony

**description:** Non-blocking leftovers from docs/reviews/2026-10-06-concurrency-audit-fixes-review.md. (1) connection.c:680,780 comments say the 2s priv graveyard 'guarantees' safety; it is a timing heuristic (a thread stalled >2s still UAFs) — soften wording or document residual risk. (2) gof_sched_run (sched.c) does not clamp S.nworkers after a worker pthread_create failure; affinity/partition routing can target a never-started worker whose queue nobody drains. (3) nostr_json_provider_install/uninstall (nostr_json_glib.c) update s_provider and json_interface in separate steps; concurrent install+uninstall can leave them inconsistent (no crash; provider silently inert) — call nostr_set_json_interface under s_provider_mu. (4) go_select_timeout measures its budget with gettimeofday (select.c:427-431,455-456); wall-clock steps skew the timeout — use CLOCK_MONOTONIC. (5) sleepers_add now takes global S.mu on every park_until (incl. 2ms gof_read slices) — contention, consider signalling only when the new entry becomes the heap minimum or when idle workers exist.


## nostrc-k2d0c [open] P2 Signet CTAP-HID: virtual authenticator has no per-caller authorization (any local hidraw user acts as identity)
root: nostrc-k2d0c — Signet CTAP-HID: virtual authenticator has no per-caller authorization (any loca
why on sheet: recon-decision

**description:** SR-06 Medium (I), ctap profile only (experimental, not a Droplet launch surface). signetd_main.c:832-839 binds the UHID device to cfg.identity; fido_ctaphid.c:307,353 call signet_fido_make_credential/get_assertion with dev->agent_id and no caller identity or policy check, and UP is always asserted (fido.c:327-330,489-491). Any local process able to open the kernel hidraw node mints/uses credentials as that agent. Remediate: document hidraw ACL requirement, gate CTAP ops on a policy/consent hook, refuse to start CTAP without an explicit owner group; keep profile unsupported until done. Review docs/reviews/signet-production-security-review-2026-11-06.md @ 62ceeb50f.

**notes:** Owner disposition 2026-11-07 (delegated to coordinator; both reviewers concur): ACCEPTED for signet-v0.8.0-rc.1. SR-06: virtual CTAP-HID profile is unsupported for rc.1 (compose.ctap.yml is experimental, not deployed). Condition: re-assess before any supported CTAP profile.

**recon pass note:** SR-06 owner disposition accepts unsupported CTAP-HID for rc.1; decide to close deferred risk until a supported CTAP profile is planned (62ceeb50fe).


## nostrc-k4p14.11 [open] P3 Raise NIP-82 spec/deployment divergences upstream
root: nostrc-k4p14 — Zapstore / NIP-82 desktop integration
why on sheet: ceremony

**description:** File with franzaps/nips and Zapstore: deb/gzip assets vs Appendix C, undocumented tags (filename, executable, variant, h, asset a back-pointer), indexer-vs-developer signing marker, key rotation/revocation, AppStream id guidance. Design docs/designs/zapstore-integration-2026-10-10.md §8.


## nostrc-k4p14.16 [open] P1 Security design: apt sync/admission split and local repo signer boundary
root: nostrc-k4p14 — Zapstore / NIP-82 desktop integration
why on sheet: ceremony

**description:** The local apt repo key is a root-install trust boundary. Specify nostr-software-sync (network, unprivileged) vs nostr-software-admit (no network, owns key; independently re-verifies signatures, chain, hashes, identity-bound approvals, control fields, monotonic versions), atomic immutable index publication, _apt-readable public tree only, Valid-Until, postinst bootstrap of sources/pin/unattended-upgrades origin, privileged staging helper for PackageKit/Flatpak system-helper hand-off. Design docs/designs/zapstore-integration-2026-10-10.md §3.2, §4.1.

**notes:** Includes nostr-software-stage polkit-gated staging helper and snapshot publication with by-hash immutable indexes (Acquire-By-Hash), stable content-addressed pool, grace retention, CI apt update during publication.


## nostrc-k4p14.17 [open] P1 Maintainer roster format, roster-authority key and revocation/denylist
root: nostrc-k4p14 — Zapstore / NIP-82 desktop integration
why on sheet: ceremony

**description:** Define the roster-authority key (separate from porter project key), kind 30000 d=nostrc-maintainers roster, signed app-id -> maintainer mapping format, out-of-band signed denylist shipped with packages, and immediate revocation behaviour (block installs/updates, drop from apt indexes/catalogs, flag installed). Design docs/designs/zapstore-integration-2026-10-10.md §6, §7.


## nostrc-k4p14.4 [open] P2 Spike S1: does Ubuntu 26.04 App Center list third-party apt/DEP-11 apps?
root: nostrc-k4p14 — Zapstore / NIP-82 desktop integration
why on sheet: ceremony

**description:** Ubuntu 26.04 VM with a local signed apt repo carrying DEP-11 metadata for one desktop app: check App Center lists, shows and installs it when not installed. Decides whether the apt bridge delivers App Center discovery or only apt updates. Time-box 1-2 days. Design docs/designs/zapstore-integration-2026-10-10.md §9.

**notes:** Go/no-go for any App Center discovery claim in docs/release notes.

**quick-win pass note:** Signed apt/DEP-11 discovery experiment requires the specified VM


## nostrc-k4p14.5 [open] P2 Spike S2: GNOME Software plugin ownership of flatpak bundles
root: nostrc-k4p14 — Zapstore / NIP-82 desktop integration
why on sheet: ceremony

**description:** Fedora VM: install a .flatpak bundle from an out-of-tree plugin (API 23); check double listing with the stock flatpak plugin, update ownership, runtime resolution without RuntimeRepo. Time-box 2-3 days. Design docs/designs/zapstore-integration-2026-10-10.md §4.2, §9.

**notes:** Acceptance: no duplicate listing, single install/update owner, runtime acquisition works or fails clearly, appstream: and nostr:naddr routes reach the same page. Fail -> plugin not shipped.

**quick-win pass note:** Plugin ownership/runtime-resolution acceptance requires the specified environment


## nostrc-k4p14.6 [open] P3 Spike S3: relay.zapstore.dev behaviour for nip82 filters
root: nostrc-k4p14 — Zapstore / NIP-82 desktop integration
why on sheet: ceremony

**description:** Confirm NIP-50 search support, REQ/filter limits (specificity >= 3), AUTH, EOSE timing with the exact filters nips/nip82 emits. Time-box half a day. Design docs/designs/zapstore-integration-2026-10-10.md §1.2, §9.

**quick-win pass note:** Exact NIP-82 filter/capability experiment remains unperformed


## nostrc-kts7j [open] P2 NIP-01 fails to compile against the current core NostrFilterBuilder declaration
root: nostrc-kts7j — NIP-01 fails to compile against the current core NostrFilterBuilder declaration
why on sheet: quickwin-decision

**description:** Verified in Linux arm64 baseline 91f7f115b during B2 visibility comparison: nips/nip01/include/nostr/nip01/nip01.h defines an anonymous NostrFilterBuilder, conflicting with libnostr/include/nostr-filter.h:352 typedef struct NostrFilterBuilder. nip01.c, test_nip01 and example cannot compile with ENABLE_NIP01=ON before visibility changes. Track separately; B2 does not rename an unrelated public type or repair this baseline.

**quick-win pass note:** nip01.h:100 and nostr-filter.h:352 use NostrFilterBuilder for different types; needs a public naming/compatibility decision


## nostrc-laxu [open] P4 report upstream: MDK 0.8 admin auto-commit of a member's own Remove commits nothing
root: nostrc-laxu — report upstream: MDK 0.8 admin auto-commit of a member's own Remove commits noth
why on sheet: ceremony

**description:** Found reading MDK v0.8.0 (575ae29d) for nostrc-2um6: messages/proposal.rs process_proposal() auto-commits a Remove-of-self proposal when the receiver is an admin via auto_commit_proposal(), whose commit_builder filter keeps only Proposal::SelfRemove, so the Remove is left out and the Commit is an empty self-update; the leaver stays. libmarmot admins commit such proposals correctly (test_private_remove_self_committed_by_admin). File upstream with a minimal repro (driver: a group without SelfRemove required, a non-admin MDK member leave_group, an MDK admin sync).

**notes:** Hit in W24 slice-B re-review R1, reproduced live (gnome/groundhog/tests/mls/test_mdk_interop.c groundhog-leaves-mdk-admin): MDK v0.8.0 messages/proposal.rs process_proposal() calls auto_commit_proposal() for a Remove-of-self when the receiver is an admin, but its commit_builder filter (|queued| matches!(queued.proposal(), Proposal::SelfRemove)) leaves the Remove out, so it publishes an empty, path-only Commit and the leaver stays. Upstream fix to propose: when the committer is an admin, let the filter admit Proposal::Remove whose removed leaf equals its sender (or commit by reference the specific queued proposal it just stored). Groundhog works around it by re-requesting at most twice (GH_MLS_SERVICE_LEAVE_REQUESTS), then telling the user the admin did not process it.


## nostrc-lf9d [open] P3 Groundhog G24: PT-1 --gui variant driving the composer and conversation view
root: nostrc-lf9d — Groundhog G24: PT-1 --gui variant driving the composer and conversation view
why on sheet: ceremony

**description:** W15 review non-blocking #6. run_pt1 in tests/privacy/test_privacy_e2e.c calls gh_store_conversations_set_draft, _set_muted_until and gh_conversation_mark_read directly, so a regression in the UI glue (e.g. a future typing hook in GhSendUi or GhComposer, or a read marker published from GhConversationView) would not be caught. Once the window can be composed on the private bus (tests/ui/send-stack.h already does this for G13), add a --gui PT-1 variant: type into the composer, open and scroll the conversation, mute and set the timer through Conversation Info, and assert the wire relay saw no EVENT and only the permitted REQ/AUTH (same PT-1 per-connection checks). Display-free run stays as is.


## nostrc-lyup [open] P2 Raise with marmot-protocol: pin the URL normalization of 0x8007 avatar-url and 0x800b default_blob_endpoints; 0x8002 media-type algorithm discrepancy
root: nostrc-lyup — Raise with marmot-protocol: pin the URL normalization of 0x8007 avatar-url and 0
why on sheet: ceremony

**description:** From the nostrc-u7cb review (M3, N1). group-avatar-url-v1.md defines validity as byte-equality with the WHATWG serializer, but WHATWG is a living standard and implementations already store different 'canonical' bytes: url 2.5.8 (MDK v0.11.0) keeps '^' raw in a path, ada-url (Node 26) encodes it; on '..' over a drive-letter-like segment ('/a/./b:/.%2e/c') url 2.5.8 keeps 'b:' and ada pops it. No implementation can be byte-compatible with every other. Ask upstream to pin the definition: a WHATWG snapshot + named reference parser, or a closed ASCII profile; the same normalization defines 0x800b default_blob_endpoints. Also N1: group-blossom-image-v1.md cites the frozen v1 media-type algorithm (under which 'image/' and 'a/b/c' are canonical), while MDK's canonicalize_marmot_media_type enforces the shared token/length rules (libmarmot follows MDK). libmarmot 0.12 meanwhile decodes 0x8007 three ways (valid/invalid/unverified) so no Commit is refused over this. Once pinned: implement it and run the reviewer's differential corpus (/tmp/rv-w24-scratch style: MDK crate vs libmarmot) in CI.


## nostrc-m5hs [open] P3 Groundhog notifications: freedesktop backend body markup at preview level
root: nostrc-m5hs — Groundhog notifications: freedesktop backend body markup at preview level
why on sheet: quickwin-decision

**description:** GhNotifier sets the preview body as plain text (line breaks collapsed, controls dropped, <=120 graphemes). GNOME uses GLib's GTK backend (no markup). Outside GNOME/portals, GLib's freedesktop backend passes the body to Notify, and servers advertising body-markup may interpret <b>/<a>/<img> from a sender's text. Decide whether to escape (and how that renders on GTK/portal backends) or detect the backend; only affects the non-default preview level.

**quick-win pass note:** Choose backend-aware escaping/rendering behavior.


## nostrc-mqrgk.6 [open] P1 Calls: cross-client interop gate with Amethyst and Nospeak
root: nostrc-mqrgk — Groundhog: NIP-AC voice/video calls compatible with Amethyst and Nospeak
why on sheet: ceremony

**description:** No public record exists of a cross-client NIP-AC call test, so Groundhog's interop has to be proven directly.

Matrix: Groundhog <-> Amethyst (v1.09.0+, Android) and Groundhog <-> Nospeak (v1.1.x, web/PWA and Android); both directions; voice and video; direct and forced-TURN; reject, busy, hangup from each side; a voice->video upgrade by renegotiation (25055). Best-effort: one Groundhog <-> Noscall voice call (no 25055).

Record SDP and NIP-AC events both ways. Turn captured events into regression fixtures for gh-call-service tests. Pin the NIP-AC revision tested (PR #2301 commit) in the report.

**acceptance_criteria:** Every matrix cell passes in a packaged Groundhog build, with results and versions recorded in the investigation report. Any failing cell has its own bug.

**notes:** 2026-11-10 replan: the wire-conformance fixtures move into nostrc-mqrgk.3. The live cross-client matrix needs physical Android devices (Amethyst, Nospeak Android) and a browser (Nospeak PWA), so agents cannot honestly close it. Agents deliver a written interop runbook (docs/) plus SDP/event capture tooling. The owner runs the matrix, and this bead stays open until then.


## nostrc-nmefa [open] P2 Signet bootstrap: /bootstrap returns live connect secret on bearer token + pubkey equality (no possession proof)
root: nostrc-nmefa — Signet bootstrap: /bootstrap returns live connect secret on bearer token + pubke
why on sheet: recon-decision

**description:** SR-05 Medium (C/I; capped — profile disabled). bootstrap_server.c:156-309: any holder of the raw token plus the public bootstrap_pubkey/agent_id receives the agent's current connect_secret inside a bunker URI; bootstrap_pubkey is compared for equality (signet_store_verify_bootstrap_token), never proven by signature. Token insertion has no production caller. Remediate before enabling the profile: require a signature over a server challenge by bootstrap_pubkey, mint a fresh single-use connect secret per handoff instead of returning the standing one, and document bearer semantics. Review docs/reviews/signet-production-security-review-2026-11-06.md @ 62ceeb50f.

**notes:** Owner disposition 2026-11-07 (delegated to coordinator; both reviewers concur): ACCEPTED for signet-v0.8.0-rc.1. SR-05: bootstrap profile ships disabled. Condition: proof-of-possession for /bootstrap MUST land before the profile is enabled.

**recon pass note:** SR-05 owner accepted disabled bootstrap profile for rc.1; decide close/defer until bootstrap is enabled (62ceeb50fe).


## nostrc-nxpb.6 [open] P0 [A5] Prove authority, migration, NSS, and local-home behavior on the pinned Linux lab
root: nostrc-nxpb — [A] Identity authority, NSS projection, local homes, and reviewed migration
why on sheet: ceremony

**description:** Size: M. A integration owner. Run the complete A data/ABI/filesystem matrix on the pinned disposable Linux image, including upgrade from reviewed legacy cache and rollback preserving ownership. Evidence commands include getent passwd n_test, id n_test, concurrent lookup loops during projection replacement, authority/projection consistency report, filesystem stat/mount/label inspection, disk-full and crash recovery. A owns its machine-readable evidence bundle and hands immutable paths/hashes to D; D alone edits docs/ACCEPTANCE_MATRIX.md and registers build/acceptance scripts.

**design:** Depends on A2, A3, A4 and D0. Provider-backed activation evidence also consumes B3 before final closure.

**acceptance_criteria:** Done only with machine-readable pass/fail/skip inventory, exact packages/images, zero required skips, negative evidence for conflicts/corruption/symlinks/mounts/disk-full, and rollback retaining UID/GID/home ownership. Missing D0 lab keeps this open. A passing SQLite unit suite, container-only test, or documentation cannot close it.

**notes:** 2026-09-20 run_nss_negative.sh PASSED on VM (Ubuntu 24.04 arm64): missing/world-writable/symlink /etc/nss_nostr.conf rejected; non-root-owned/world-writable/symlink projection DB rejected; healthy 0644 root config+db resolves n_active; unknown->NOTFOUND; and NO -wal/-shm/-journal sidecars created after lookups (confirms immutable read-only reader). A5 NSS fail-closed acceptance evidence complete.


## nostrc-hoth [open] P3 [epic] Native EDS backends for Nostr — implement docs/designs/eds-nostr-backends.md (W0–W11)
root: nostrc-prqu — [epic] Nostr as a first-class GNOME primitive: kind dispatch, share-to, wallet a
why on sheet: recon-decision

**description:** Implementation epic for the design landed by nostrc-00i0 (docs/designs/eds-nostr-backends.md, 24 decisions). Gate W0 = maintainer answers to §17 questions (package naming evolution-nostr vs nostr-eds; disabled-by-default materialisation; NIP-05→EMAIL; delete nostr-dav?; drop kind 30085; refuse recurrence; kind-scoped signer ACL; ProfileRelays=; vendoring e-test-server-utils). Then W1 core split + REQ/EOSE + created_at + TZID + sig verify (L) → W2 common module (M) → W3 registry module + CLI (L) → W4 calendar backend (XL) → W5 invitations/RSVP (L) → W6 address book (XL) → W7 tests+CI (L) → W8 packaging (M) → W9 migration/docs (M) → W10 delete nostr-dav front (M) → W11 follow-ups. File one child bead per W-item when W0 is answered. Ground-truth nostr-dav bugs already filed: nostrc-ir7c (created_at=0), plus REQ-never-sent and TZID+Z (check the design §Ground truth for bead ids).

**recon pass note:** Implementation epic has no child work; maintainer must answer design docs/eds-nostr-backends.md §17 before W0/children can be scoped.


## nostrc-qp24 [open] P2 Groundhog GNOME messaging app (NIP-17, NIP-29, Marmot MLS)
root: nostrc-prqu — [epic] Nostr as a first-class GNOME primitive: kind dispatch, share-to, wallet a
why on sheet: ceremony

**description:** Active implementation epic. Reconciled plan: docs/plans/groundhog-gnome-messaging-2026-09-25.md. On 2026-09-27 an opt-in read-only Groundhog shell, partial nostr-gtk standalone core, Marmot AppDataUpdate wire parser and static metadata/signer adapter landed locally; none constitutes functional messaging. Kind-30443 KeyPackages and nostr-dispatcher were prior baseline. Child beads nostrc-qp24.1-.16 carry detailed acceptance and dependencies; W1a/W1b/W2a/W3a remain in progress, all transports, storage, notifications and packaging remain open. Keep epic open until launch/interop/release gates pass. No push while clean CTest and formal peer approval are unmet.

**acceptance_criteria:** All child beads closed with evidence; clean build/full CTest, independent NIP-17 and adopted Marmot interop, GNOME manual/privacy tests, version/source manifest agreement and formal APPROVED review; only then merge/push master.


## nostrc-qp24.1 [open] P2 W0 freeze GNOME/Groundhog compatibility contract
root: nostrc-prqu — [epic] Nostr as a first-class GNOME primitive: kind dispatch, share-to, wallet a
why on sheet: ceremony

**description:** Record supported distro GTK/libadwaita versions, signer-service methods, dispatcher Handler2 registration, session relay/publisher semantics, notification ownership, adopted Marmot gap matrix, legacy-443 read policy and third-party interop peer. No app API changes in this bead.

**acceptance_criteria:** Evidence matrix in plan with verified source refs and target distro; explicit choices for app ID, service lifecycle, legacy read policy, peer/version, baseline build/test results.

**notes:** 2026-09-27 partial W0 evidence: org.nostr.Groundhog fixed app ID; dispatcher Handler2+app action; Debian/RPM already require libadwaita >=1.5; Marmot adopted registry confirms 30443/445, marmot-ts candidate peer only. Legacy-443 read policy, notifier ownership bus contract, pinned interop peer and full baseline matrix remain open.


## nostrc-qp24.10 [open] P2 W4 NIP-17 DM transport and conversation state
root: nostrc-prqu — [epic] Nostr as a first-class GNOME primitive: kind dispatch, share-to, wallet a
why on sheet: ceremony

**description:** Implement per-recipient plus sender-self ephemeral 1059 wraps over strict recipient 10050 relays; verified 13/14/15 receive; canonical participant-set room identity; targeted fanout, durable outbox/cache and EOSE/live merge. Text-first; attachment enablement requires separate safe-media bead.

**acceptance_criteria:** Two peers + multi-recipient + restart/offline tests; no 10002 fallback; sender/rumor binding, tamper, duplicate, partial OK, missing signer/10050 and account switch tests; independent current-client interop.


## nostrc-qp24.11 [open] P2 W4b NIP-17 encrypted attachments
root: nostrc-prqu — [epic] Nostr as a first-class GNOME primitive: kind dispatch, share-to, wallet a
why on sheet: ceremony

**description:** Implement kind-15 only after authenticated encrypted upload/download, MIME/size/hash checks and no plaintext temp files; keep UI affordance disabled before acceptance.

**acceptance_criteria:** Refined by charter G21 (nostrc-qp24.39, core) and G22 (nostrc-qp24.40, UI); docs/designs/groundhog-privacy-ux-charter-2026-09-28.md §8.2/§8.5: the §9.2 attachment tests AT-1..AT-9 pass in CTest and hosted CI (AT-1 round trip with EXIF GPS stripped, x/ox correct; AT-2 tampering caught by x before decryption and by the GCM tag; AT-3 download cap +1 KiB; AT-4 decode guard; AT-5 no plaintext on disk; AT-6 kind-24242 key is not the account without per-server consent; AT-7 no auto-download; AT-8 cancel; AT-9 Tor through H3), plus interop with an independent client (nostrc-532h) and a locked-signer case; independent review APPROVED.


## nostrc-qp24.12 [open] P2 W5 NIP-29 group transport and admin
root: nostrc-prqu — [epic] Nostr as a first-class GNOME primitive: kind dispatch, share-to, wallet a
why on sheet: ceremony

**description:** Implement relay-authoritative group identity and snapshots, kinds 9-12 with 39000-39003, create/join/leave, admin 9000/9001/9002/9005/9009, policy-aware roles, pending/reject/duplicate OK, migration warning and controls.

**acceptance_criteria:** Same h on two relays isolated; admin/nonadmin, pending join then admission, final denial, duplicate, partial member snapshot, AUTH/CLOSED and restart tests against policy-capable local relay.


## nostrc-qp24.12.2 [open] P2 W5b NIP-29 core residuals: unknown 39000 tags, future-dated snapshots, timeline source, NIP-29 build wiring
root: nostrc-prqu — [epic] Nostr as a first-class GNOME primitive: kind dispatch, share-to, wallet a
why on sheet: ceremony

**description:** Residuals from the GTK-free core (gnome/groundhog/src/nip29, nostrc-qp24.12.1) to settle before W5 wiring:
- gh_nip29_template_edit_metadata emits only modelled fields (name/picture/banner/about, private/restricted/hidden/closed/livekit, supported_kinds, parent, child). kind:9002 is PUT, so relay-specific 39000 tags would be dropped by an edit; decide whether to preserve unknown tags.
- Relay-signed snapshots are admitted with any non-negative created_at; a far-future timestamp from a bad relay clock pins that kind until restart. Decide a skew bound or surface it.
- The service must feed GhNip29TemplateContext.recent (newest-first, same relay, author known) from its EOSE-aware timeline; no ring buffer exists yet.
- Relay key comes from NIP-11 self (legacy pubkey); key rotation requires a new GhNip29Group (by design).
- Groundhog's CMake add_subdirectory's nips/nip29 when ENABLE_NIP29=OFF (same pattern as seahorse); integrator may prefer forcing ENABLE_NIP29 when BUILD_GROUNDHOG=ON at top level.
- Role capabilities are unknown without a caller GhNip29RolePolicy; W5 needs a per-relay policy source or must use UNKNOWN_POLICY as 'attempt and show OK'.

**recon pass note:** No implementation cited; core residual decisions and EOSE-aware timeline/build wiring remain.


## nostrc-qp24.13 [open] P2 W6 Marmot app integration
root: nostrc-prqu — [epic] Nostr as a first-class GNOME primitive: kind dispatch, share-to, wallet a
why on sheet: ceremony

**description:** Wire adopted libmarmot/GObject into Groundhog: 30443 discovery/selection, 444 Welcome, direct 445 routing, encrypted state, staged send and add/remove/admin/metadata UI with owner/admin distinction.

**acceptance_criteria:** Two-device and third-party adopted-spec interop; crash/retry and removed-member cannot decrypt; no legacy-only loopback counted as acceptance.

**notes:** W20 part 1 (branch groundhog/w20-mls-service, commits e6aeff41 libmarmot marmot_get_group_members, 44952498 model/NIP-17 plumbing, 33f4c56c GhMlsService): per-account service over GhStoreMarmot; KeyPackage publish/rotate; consented KP lookup (PT-8); create + one Add Commit via gh-mls-commits; Welcomes gift-wrapped to 10050 and received via DM inbox sink; kind-445 subscriptions (ephemeral AUTH); sends ratchet-before-publish; add/remove/leave/metadata; MLS rooms in GhConversationStore. Tests groundhog-mls-service, groundhog-privacy-mls (CI lists). GH_FEATURE_ENCRYPTED_GROUPS stays 0. UI part filed as a discovered-from bead. Not closed: acceptance needs two-device and third-party interop.
W20 review (c01fdd01) fixes on groundhog/w20-mls-service: 52049b01 (B1 cursor bounded + accepted-only; M1 held queue; M3 join from Welcome; M4 tests), 26f478fd (M2 group tag + per-group store dedup), 970b432d (set_admins), 025326b2 (B2 account-proof enrollment, version-guarded), 524924f2 (test fix). Integration with libmarmot 0.10.0: branch groundhog/w20-mls-service-0.10 (merge of marmot/w20-identity-parent, test_commits.c RUN list resolved); 94/94 focused ctest and Linux gate pass on both.

**recon pass note:** All cited implementation commits are unreachable; GH_FEATURE_ENCRYPTED_GROUPS stays disabled and required two-device/third-party interop remains (recon-targets-dump.md).


## nostrc-qp24.14 [open] P2 W7 notification ownership and GNOME polish
root: nostrc-prqu — [epic] Nostr as a first-class GNOME primitive: kind dispatch, share-to, wallet a
why on sheet: ceremony

**description:** Coordinate shipped nostr-notify-daemon with Groundhog on per-account bus ownership/handoff, no duplicate alerts. Implement private GNotification, mute/coalesce/withdraw and cold-action routing plus distro packaging.

**acceptance_criteria:** Closed-window receive for all three backends, daemon restart/handoff, lock-screen privacy, 100-message burst, GNOME Settings entry and Debian/RPM install checks; accessibility/manual matrix recorded.


## nostrc-qp24.15 [open] P2 W8 release verification and versioning
root: nostrc-prqu — [epic] Nostr as a first-class GNOME primitive: kind dispatch, share-to, wallet a
why on sheet: ceremony

**description:** Perform clean CMake and full CTest, dual-build checks for touched libraries, installed consumer, schemas/AppStream/desktop validation, protocol interop matrix, component version/source/manifest reconciliation and peer review before push.

**acceptance_criteria:** All named gates pass with recorded commands/results; no component release tag column changed absent actual tag; APPROVED review received; only then merge and push master.

**notes:** 2026-09-27 clean default macOS CMake build passed. Full CTest -j8: 341/346 pass, five fail; serial rerun resolves gnostr-test-signer-nip55l-identity, leaving three relayd WS failures and webext /proc/self/exe failure. Pre-push gate BLOCKED by nostrc-7xnt and nostrc-nfwk. Groundhog GUI smoke not in default option; separate focused tests pass with one GUI skip.
2026-09-27 wave-2 clean BUILD_GROUNDHOG=ON configure/build passed in /tmp/nostrc-groundhog-w2-clean. Full CTest -j4: three relayd WS tests fail plus native-host E2E timed out because binary was built before final macOS test fix; focused rebuilt native-host E2E then passed (4.56s). Fresh full rerun and relayd repair pending. No push.
2026-09-27 final wave-2/3 clean BUILD_GROUNDHOG=ON configure/build passed in /tmp/nostrc-groundhog-final-20260927. Full macOS CTest -j4: 355/355 passed, with test_nip5f_tcp and groundhog-launch explicitly skipped. This is local automated proof only: GNOME GUI, Linux, installed shared consumer, NIP17/NIP29/MLS interop, signer host-mode and peer approval remain. No push yet.

**recon pass note:** No release-verification closeout/approved review; notes list missing Linux, installed-consumer, protocol interop and peer approval gates.


## nostrc-qp24.47 [open] P3 GhStoreKey: real-service tests for interactive unlock and keyring-creation prompts
root: nostrc-prqu — [epic] Nostr as a first-class GNOME primitive: kind dispatch, share-to, wallet a
why on sheet: ceremony

**description:** G03's KC-6 (tests/store/test_store_key_keyring.c) covers store/lookup/delete, isolation, malformed items and the locked keyring in background mode against a real gnome-keyring, but the INTERACTIVE paths that make the service prompt (SECRET_SEARCH_UNLOCK on locked items, secret_service_unlock of the default collection after an empty search, secret_service_store prompting to unlock/create the default keyring, prompt dismissal -> LOCKED) are only exercised through the in-process FakeSecret. Add a scripted prompter on the private test bus (e.g. gcr's mock prompter / org.gnome.keyring.SystemPrompter replacement answering accept/dismiss) and assert: accepted unlock returns the key, dismissed unlock returns GH_STORE_KEY_ERROR_LOCKED without hanging, and interactive first open with no default keyring creates one.


## nostrc-qp24.7 [open] P2 W2c encrypted MLS durable commit lifecycle
root: nostrc-prqu — [epic] Nostr as a first-class GNOME primitive: kind dispatch, share-to, wallet a
why on sheet: ceremony

**description:** Implement encrypted-at-rest MLS state with transactional staged publish/acknowledge/merge/rollback/recovery; same signed event reused across relays, idempotent restart, retained epochs and conflict repair.

**acceptance_criteria:** Crash-injection cuts at record write, first/later OK, apply and rollback; disk-full/locked key tests fail closed; third-party convergence and removed-member isolation pass.

**notes:** W19 (branch marmot/w19-durable-commits, 5661f8d1, not pushed): libmarmot 0.7.0 storage transaction hooks (one txn per operation), GhStoreMarmot implements them, gh-mls-commits lifecycle (stage/answer/resume, idempotent republish), late messages via retained parent, crash cuts at every write, canary scan. Follow-ups: nostrc-ai04 (P1), nostrc-wf71. Awaiting review; not closed.


## nostrc-qp24.8 [open] P2 W3a Groundhog build shell and adaptive UI
root: nostrc-prqu — [epic] Nostr as a first-class GNOME primitive: kind dispatch, share-to, wallet a
why on sheet: ceremony

**description:** Create independent Groundhog target, GApplication/window, AdwNavigationSplitView list/detail, accessible empty/error/onboarding states, matching app ID/schema/desktop/metainfo/icons. No private Gnostr linkage. Keep new UI behavior disabled until services ready.

**acceptance_criteria:** BUILD_GROUNDHOG=ON builds/installs independently; cold and compact launch works; keyboard/screen-reader/RTL/high-contrast smoke; Gnostr side-by-side; version row for new app.

**notes:** 2026-09-27: implementation delegated in dedicated Groundhog worktree; coordinator retains integration/review/push authority.
2026-09-27 partial integration: 3669e3c2 (cherry-picked dda49cdc) adds opt-in read-only app shell, schema/desktop/metainfo/icon. Coordinator independently rebuilt standalone target: 4 focused tests passed, GUI smoke skipped on macOS. No accounts/transports; GNOME GUI, accessibility and Gnostr side-by-side checks remain. Bead stays in_progress.
2026-09-27 integrated 64752709: accessible list/status labels, state-transition-only announcements/action focus, no dimming status CSS, testable shell extraction. groundhog-shell/account-ui tests actually ran and passed in clean 358-test macOS suite; Groundhog 0.3.0 MINOR after signer PATCH. Still in_progress for real GNOME screen-reader/RTL/high-contrast and side-by-side acceptance; focus guard and macOS GResource crash tracked qp24.8.1/.2.

**recon pass note:** `3669e3c2`, `64752709`: shell and accessibility work landed; GNOME screen-reader/RTL/high-contrast and Gnostr side-by-side acceptance remain.


## nostrc-qp24.8.2 [open] P2 Diagnose Groundhog macOS opt-in GUI smoke timeout
root: nostrc-prqu — [epic] Nostr as a first-class GNOME primitive: kind dispatch, share-to, wallet a
why on sheet: ceremony

**description:** The cross-platform GResource crash is fixed by a39f470f (generated manual registration, headless regression; Ubuntu Xvfb 14/14). On macOS the opt-in GROUNDHOG_RUN_GUI_SMOKE=1 test still times out after getting past resource initialization; default CTest skips this GUI case. Diagnose the post-initialization hang on macOS, separate non-GNOME host limits from app lifecycle defects, and keep installed GNOME GUI acceptance distinct. Do not hide the timeout behind an unconditional pass or claim Linux Docker acceptance proves macOS GUI behavior.

**acceptance_criteria:** Opt-in macOS GUI smoke reaches a bounded successful exit, or a reproducible environment-only limitation is documented with a minimal case; no unconditional skip disguises an app lifecycle hang. Installed GNOME launch and accessibility acceptance remain separate.

**notes:** 2026-09-27 post-integration: cross-platform resource crash fixed on master as a39f470f; remaining bead scope is macOS opt-in GUI smoke timeout only. Linux controlled display smoke and headless resource regression passed; macOS opt-in GUI acceptance remains open.

**recon pass note:** `a39f470f`: GResource crash fixed; macOS opt-in GUI smoke timeout remains undiagnosed.


## nostrc-qp24.9 [open] P2 W3b Groundhog account and background lifecycle
root: nostrc-prqu — [epic] Nostr as a first-class GNOME primitive: kind dispatch, share-to, wallet a
why on sheet: ceremony

**description:** Wire Groundhog-only active account preference, metadata discovery, signer method states, generation cancellation and windowless held user-session lifecycle. Implement dispatcher Handler2/URI fallback with account-scoped validation.

**acceptance_criteria:** Switching Groundhog account leaves Gnostr unchanged; signer absent read-only; stale callbacks discarded; cold URI/Handler2 activation finds correct account/thread; close-window service remains active and stops on logout.

**notes:** 2026-09-27 integrated ac1ceb05 + d4447c1f: metadata-only Groundhog account selection/signer-reachability UI, generation invalidation and headless tests. Groundhog 0.2.0 MINOR in CMake/manifest. A clean combined BUILD_GROUNDHOG=ON build and full macOS CTest passed 355/355 (groundhog-launch skipped without GUI). Bead remains open: no Handler2/URI, background service, NIP46/NIP55L execution, relay lists or GNOME GUI proof; nostrc-qp24.3.1 tracks server-side cancellation.

**recon pass note:** `c9329652`: account-bound relay discovery landed; Handler2/URI, background service, signer execution, and GNOME acceptance remain.


## nostrc-q3tj [open] P3 libmarmot: reject kind:445 envelopes signed by a member's account key
root: nostrc-q3tj — libmarmot: reject kind:445 envelopes signed by a member's account key
why on sheet: ceremony

**description:** nostrc-6r6s made marmot_process_message() verify the kind:445 id and signature. Its open question was not settled: MIP-03 / transports/nostr.md require a fresh ephemeral key per kind:445, never the account key. A receiver could refuse (or at least flag) an envelope whose pubkey equals the credential identity of any current member, since such an event publicly links that member to the group. Decide whether the spec wants receivers to enforce it; if so, check after the NIP-44 layer (the member list needs the MLS state), with no state change on rejection, and test it.


## nostrc-qc4s [open] P3 Groundhog: the app code that reads the last-seen marker for backfill notifications is untested (surviving mutant)
root: nostrc-qc4s — Groundhog: the app code that reads the last-seen marker for backfill notificatio
why on sheet: ceremony

**description:** W18 review non-blocking #3.


## nostrc-rb0e.1 [blocked] P0 [D0] Provision and pin the real Linux desktop, Samba, AD, relay, signer, and Windows acceptance lab
root: nostrc-rb0e — [D] Samba credentials, domain desktop, packaging, and installed release gates
why on sheet: ceremony

**description:** Size: M. Release/lab owner must provision the missing real acceptance environment; current macOS arm64 plus Docker Linux arm64 is sufficient only for portable/unit/container foundations, not desktop release claims. Required: snapshot-capable Ubuntu 24.04 amd64 GDM/GNOME VM with console break-glass; standalone Samba VM; separate Samba AD DC and joined desktop VM; Windows 11 24H2 client; GNOME Files/GVfs client; deterministic relay fault injector; controllable cryptographic NIP-46 signer; named real external signer/device; package repository snapshot; network/clock/disk/process/database fault injection. Freeze image hashes, exact package builds, signer/deployment identifiers, NIP revisions, compiler/sanitizer versions, and evidence paths in docs/ACCEPTANCE_MATRIX.md. Implementation work later uses the shared isolated branch, but tracker state remains in main.

**design:** This is an explicit blocker for installed acceptance/review children, not for portable contract/unit/container work. No claim of full Linux desktop feasibility exists until this child and the relevant Phase 0b gates pass.

**acceptance_criteria:** Done only when every lab role is reachable and resettable, exact hashes/versions are recorded, break-glass recovery is exercised, secrets are absent from snapshots/logs, and smoke evidence exists for real GDM worker PAM dispatch, controlled relay frames, Samba dedicated-instance isolation, AD join/trust, Windows Explorer, GNOME Files, and signer approval. Record machine-readable pass/fail/skip inventory. Missing infrastructure stays BLOCKED; Docker-only, synthetic PAM, Samba client-only, mock signer, or docs are not release acceptance. No required GDM/AD/Windows case may be converted to skip.

**notes:** 2026-09-20 Local lab hardware now available: Apple M4 Max (arm64) running UTM. ONE Ubuntu 24.04 VM is insufficient for any full suite: gdm needs 6 roles incl external_signer+controlled_relay/signer+fault_injection; smb needs a Windows 11 client + GNOME Files client; winbind needs a separate Samba AD DC. Architecture mismatch: matrix pins amd64, host is arm64 (see D-arch). CRITICAL: current build cannot install a login runtime — NOSTR_HOMED_ENABLE_AUTH_INSTALL is FATAL_ERROR (no PAM module/broker/NSS .so). So acceptance suites cannot run meaningfully until B4 (zcll.5) broker/PAM install and A3/A5 (nxpb.4/.6) NSS install ABI land. Lab correctly remains blocked.


## nostrc-rb0e.11 [open] P0 [D10] Run integrated installed-system rollout, rollback, and cross-product evidence gate
root: nostrc-rb0e — [D] Samba credentials, domain desktop, packaging, and installed release gates
why on sheet: ceremony

**description:** Size: L. Release owner. On pinned lab, install inactive packages; backup/report/import reviewed legacy state; enroll both providers; provision/adopt local homes; activate NSS then GDM canary; exercise standalone SMB and domain paths; inject reboot/disable/network/disk/process/DB faults; roll back each activation step; collect redacted machine-readable evidence and incident procedures. This is implementation evidence feeding E, not the independent final review itself.

**design:** Depends directly on product/acceptance children, not A-D epic closure. E performs independent review after this evidence exists.

**acceptance_criteria:** Done only when A5, B6, C6, D7-accept, D8-accept and D9 pass with zero required skips; both providers, ordinary local homes, standalone Explorer/GNOME Files, domain GDM, console recovery and cross-route isolation survive the matrix. Include package manifests, exact commands/versions, PAM graph, recordings/traces, crash matrices, migration reports, sanitizer results, limitations and incident runbooks. Full desktop release cannot be claimed on macOS/Docker-only evidence. Roaming tests do not count.


## nostrc-rb0e.12 [open] P1 [D7-accept] Prove Explorer and GNOME Files standalone SMB interoperability and revocation
root: nostrc-rb0e — [D] Samba credentials, domain desktop, packaging, and installed release gates
why on sheet: ceremony

**description:** Size: M. Samba interoperability owner. On D0 clients, exercise the D7 client plus D5-D6 server for approved/disallowed shares, credential caching, expiry/rotation, delivery retry/loss, normal/forced revocation with Windows Explorer, GNOME Files and smbclient using interactive password input. Record smbstatus before/after each state.

**design:** Depends on D7 implementation and D0. This is required by D10 and final E review.

**acceptance_criteria:** Done only when Explorer and GNOME Files access only approved shares; cached old credentials fail after invalidation; delivery/refetch/ack windows behave exactly; normal rotation limitation for live sessions is recorded; forced dedicated-instance restart disconnects all and prevents revoked reconnection; durable-handle/multichannel behavior is evidenced; supervisor failure and expiry bounds hold; no password appears in evidence. Docker/API-only tests cannot close.

**notes:** Q5 rerun 2026-09-26 (docs/reviews/samba-server-windows-acceptance-rerun-2026-09-26.md, bead nostrc-nud0): Explorer + GNOME Files both GREEN in shipped code path (Wave 5 P1 fixes 5db84f7a validated). W1-W9 + G1-G2 all pass with no lab-only workarounds. Signing/dialect: SMB 3.1.1 Encrypted=True. Revocation still validated via prior d7-gvfs-acceptance-2026-09-22.md; this rerun re-confirms the interoperability leg.

**recon pass note:** `b4b044b0`: Explorer/GNOME Files Q5 interoperability is green; remaining revocation, delivery-window, durable-handle/multichannel, and failure-bound evidence not established in cited notes.


## nostrc-rb0e.13 [open] P1 [D8-accept] Prove real joined-host GDM winbind login, caches, homes, and route isolation
root: nostrc-rb0e — [D] Samba credentials, domain desktop, packaging, and installed release gates
why on sheet: ceremony

**description:** Size: M. Domain acceptance owner. Install D8 profile on the pinned joined desktop and exercise online domain GDM login, TGT/cache behavior, logout cleanup, domain home creation and cross-route failures; test optional cached mode separately if enabled.

**design:** Depends on D8 implementation and D0; required by D10 and final E review.

**acceptance_criteria:** Done with net ads testjoin, wbinfo -t, getent/id, real GDM and klist evidence plus negatives for wrong password, disabled account, DC unavailable/offline disabled, broken trust, winbind outage, same short names and range conflicts. Domain home is 0700/idempotent; local Nostr and break-glass work during failures; no Nostr fallback or Nostr-to-Kerberos claim. Missing AD/GDM lab keeps open.


## nostrc-rb0e.2 [blocked] P0 [D1] Obtain explicit approval or rejection of the proposed password-mediated standalone SMB contract
root: nostrc-rb0e — [D] Samba credentials, domain desktop, packaging, and installed release gates
why on sheet: ceremony

**description:** Size: S. Product/security decision owner. The proposed v1 is not passwordless SMB and not Nostr-to-Kerberos: a fresh Nostr proof authorizes a dedicated random 24-hour Samba password for a managed standalone server, which the user enters into unmodified Explorer/GNOME Files. Record explicit authorized approval, requested amendments, or rejection before Phase 0b/implementation. State credential display/clipboard/export UX, caching limitations, active-session semantics, independent server mapping/revocation and dedicated-instance forced disconnect.

## Alternatives Considered
1. Approve the proposed standard-client password bridge with the documented limits. 2. Amend duration, delivery or revocation policy while preserving the same fundamental contract, then re-review Phase 0b. 3. Reject it and stop the mandatory standalone pillar pending a separately specified passwordless/KDC/certificate federation program. Silent omission or treating PAM/Nostr as SMB auth is not an alternative.

**design:** No implementation or feasibility claim. This decision blocks standalone Phase 0b and all standalone SMB code, but not the independent domain route.

**acceptance_criteria:** Done only with an explicit human decision and dated rationale in the bead. Approval must acknowledge password reuse window, NT-hash exposure, standard-client caching, no guaranteed active-session termination on rotation, separate workstation/server authority, and that forced revocation restarts the dedicated instance. Rejection blocks the required standalone pillar and triggers a separately reviewed federation/product redesign; it must not be interpreted as permission to silently omit the pillar. The plan alone is not approval.

**notes:** User approval requested for the proposed dedicated Samba password contract. No answer received; must not equate Nostr proof with native passwordless SMB or Kerberos. Portable independent work may proceed; credential issuance D3/D5 gated.


## nostrc-rb0e.4 [open] P0 [D3] Phase 0b: prove standalone Samba adapter, SID stability, HTTPS boundary, and revocation feasibility
root: nostrc-rb0e — [D] Samba credentials, domain desktop, packaging, and installed release gates
why on sheet: ceremony

**description:** Size: M. Samba/security owner. In disposable pinned VM, prove tdbsam create/update/disable/re-enable and stable UID/GID/SID inspection; select packaged Python passdb binding or locale-independent pdbedit fixture; freeze absolute commands/config selection/stdin/timeout/crash behavior. Select maintained HTTPS/TLS frontend plus credential-checked local privileged authority, certificate lifecycle and dedicated Samba instance isolation. Prove rotation does not revoke active sessions, then dedicated restart/durable-handle/multichannel/watchdog behavior.

**design:** Depends on D0, D1 and D2. Phase 0b is a gate before D5-D7; no production daemon is implemented here.

**acceptance_criteria:** Done only with exact package hashes, adapter/API/CLI fixtures and exit statuses, password-through-pipe proof, no ambient passdb targeting, collision/takeover negatives, TLS routes/limits/no redirects/no permissive CORS, privileged revalidation boundary, stable SID after rotation, old-password rejection with old password allowed period 0 where supported, SMB2/3 downgrade/guest/plaintext refusal, dedicated-instance stop isolation, watchdog evidence and accepted UX contract D1. If any load-bearing contract fails, keep standalone pillar blocked; do not claim feasibility from command help or docs.


## nostrc-rb0e.5 [open] P0 [D4] Phase 0b: prove winbind join, idmap, real GDM PAM dispatch, and credential-cache behavior
root: nostrc-rb0e — [D] Samba credentials, domain desktop, packaging, and installed release gates
why on sheet: ceremony

**description:** Size: M. Domain/Linux owner. On separate pinned AD DC and joined desktop VM, prove DNS/time/join/trust, winbind NSS, non-overlapping tdb/idmap_rid ranges, fully qualified names, actual GDM PAM routing, pam_winbind auth/account/session, KRB5CCNAME cache ownership/cleanup, domain home behavior, no fallback to Nostr/local after domain failure, and local/Nostr recovery during DC/winbind outage. Capture whether Kerberos falls back to samlogon.

**design:** Depends on D0 and D2, and consumes A/B namespace/PAM contracts. Independent of D1/standalone credential approval.

**acceptance_criteria:** Done with net ads testjoin, wbinfo -t, getent passwd 'DOMAIN\user', id 'DOMAIN\user', real GDM login and klist traces on exact packages; negatives for wrong password, disabled account, broken trust, DC unavailable/offline disabled, short-name collisions, range overlap, stale membership/cached-login policy, logout cleanup and domain-home ownership. Do not claim Kerberos-only enforcement unless proven. Missing actual AD/GDM lab keeps blocked; Samba client/container simulation is insufficient.


## nostrc-sq85 [open] P2 Upstream (marmot-protocol): one member can rewrite recent history or evade a removal under the longest-branch rule
root: nostrc-sq85 — Upstream (marmot-protocol): one member can rewrite recent history or evade a rem
why on sheet: ceremony

**description:** W25 slice N review L3 (spec-level, informational; MDK v0.11.0 shares it). Under protocol-core/convergence.md's branch selection (higher effective_commit_depth first), any single member can (1) publish a deeper chain of ordinary self-update Commits from up to max_rewind_commits (5) epochs back and so withdraw every other member's messages in those epochs, and (2) defeat a depth-1 admin removal of itself with two self-updates from the removal's parent epoch. Also a self-witness (score 1, the committer's own message) beats an unwitnessed privileged Commit in a same-epoch race. libmarmot's per-committer bound (4 retained losers) incidentally limits one account to about 3 rewritten epochs; nothing else does. Raise upstream: removal finality under depth rules (a realized removal should not be undone by the removed member's own deeper branch; w1m0 remaining item 6), and whether ordinary self-update chains should count toward depth (or only privileged Commits / Commits by distinct committers). State it in Groundhog's threat model meanwhile. Not a libmarmot defect: libmarmot matches MDK here (72/72 fork orders).


## nostrc-svsj [open] P1 gnostr: kind-1/kind-7 publishing fails under nostrconnect (NIP-46) login
root: nostrc-svsj — gnostr: kind-1/kind-7 publishing fails under nostrconnect (NIP-46) login
why on sheet: recon-decision

**description:** Notes (kind 1), NIP-25 reactions (kind 7), and likely other GNostrJsonBuilder-built events (kind 5/6/1111/1985, NIP-34 bug report) fail to publish when logged in via nostrconnect, while NIP-17 DMs work. Root cause analysis: unsigned templates built by GNostrJsonBuilder omit the pubkey field, unlike the working NIP-59 seal/gift-wrap path which serializes a NostrEvent with pubkey set via nostr_event_serialize_compact. Remote NIP-46 signers commonly reject or mis-handle templates without pubkey. Fix: normalize NIP-46 sign requests centrally in GnostrSignerService (inject user pubkey, validate mismatches, validate signed result), improve NIP-46 failure classification, and make the kind-7 reaction publish path handle an empty write-relay list explicitly.

**notes:** 6378eff9: ROOT CAUSE of the Post-button segfault found via lldb backtrace and fixed. It was NOT the signing path: composer template <signal> closures carried a raw swapped pointer to the composer; when publish success force-closed the compose dialog (possible mid-gesture once nostrconnect publishing started working), GTK retained the button through the active input sequence and later invoked on_post_clicked with a finalized composer (UAF). Fixed: lifetime-tracked g_signal_connect_object for all composer buttons (.blp/.ui signal bindings removed), clear-then-idle-deferred dialog close in publish_finish_if_settled, strong refs in file-chooser/upload/draft async callbacks. Awaiting user confirmation that Post now publishes cleanly under nostrconnect; then this issue can close.

**recon pass note:** `278b2addb`, `704643e1`: signing normalization/reaction handling landed; remaining acceptance is owner confirmation that nostrconnect posting now succeeds.


## nostrc-ew9qv [open] P2 G04 follow-up: Control1 coverage via real transports, export delivery races and crypto-result logging independence
root: nostrc-u6v55 — Grotto Signer UX: premiere Nostr signer for GNOME/Ubuntu (plan 2026-10-12)
why on sheet: ceremony

**description:** G04 review coverage gaps (docs/reviews/grotto-g04-control1-security-contract-review-2026-10-13.md §Coverage gaps), not demonstrated defects: (1) signer/clients uses fabricated SignerCaller structs; add real NIP-5F peer-credential, browser-bridge origin and NIP-46 authenticated cases incl. authority isolation across origins; (2) identity switching through a second real stored identity via selector/gate, not grotto_clients_record directly; (3) export worker held while the approver exits/execs (re-attestation refusal), shutdown delivery suppression, wipe paths; (4) logging-failure independence proven on a verified sign_event and real NIP-44 encrypt/decrypt result, not only get_public_key; (5) decide whether pre-request rejections (already paused, invalid arguments) belong in activity and test it; (6) an idle (timer-driven) 30-day retention case. F1/F2 regressions were added in the G04 review fix.


## nostrc-u6v55.13.1 [open] P2 G13 installed GNOME 46/50 Shell indicator acceptance
root: nostrc-u6v55 — Grotto Signer UX: premiere Nostr signer for GNOME/Ubuntu (plan 2026-10-12)
why on sheet: ceremony

**description:** Delivery G13 is closed, but no live Shell acceptance was run. Execute the Shell section of docs/testing/grotto-manual-acceptance.md and the full gnome/nostr-shell-extension/README.md matrix on GNOME 46 and 50, including Ubuntu AppIndicator deduplication. Private-bus tests are not live Shell evidence.

**acceptance_criteria:** Attach dated real-session results for badge, unknown state, review activation, pause/resume cancellation/confirmation, Quit/absent GUI, daemon owner replacement, disable/re-enable/lock cleanup and a11y. Leave open until both versions pass.

**notes:** Exact live Shell steps C1-C5 and all existing extension README matrix obligations are consolidated in docs/testing/grotto-manual-acceptance.md; NOT RUN on GNOME 46 and 50. GJS fake-bus checks are automated evidence only.


## nostrc-u6v55.14.1 [open] P1 G12 installed Ubuntu release matrix and accessibility acceptance
root: nostrc-u6v55 — Grotto Signer UX: premiere Nostr signer for GNOME/Ubuntu (plan 2026-10-12)
why on sheet: ceremony

**description:** Owner-authorized G12 handoff: run docs/testing/grotto-manual-acceptance.md on clean Ubuntu 24.04 stock GNOME, 24.04 Ubuntu session and 26.04. No real desktop is available to the G12 implementation session. Preserve NOT RUN until dated evidence is attached. Preview promotion stays blocked.

**acceptance_criteria:** Complete every platform cell, Orca/keyboard/RTL/200 percent/360px checks and light/dark screenshot set; record package/GTK/Adwaita/GLib/Shell versions and sign off promotion separately. Consume nostrc-u6v55.9.1, G13 Shell and G06 physical-camera/native-unit handoffs.


## nostrc-u6v55.15 [open] P2 Release policy: transition legacy desktop-bundle package versions to independent Grotto 0.1.0
root: nostrc-u6v55 — Grotto Signer UX: premiere Nostr signer for GNOME/Ubuntu (plan 2026-10-12)
why on sheet: ceremony

**description:** G12 adds standalone Debian/RPM/Arch/Nix recipes using Grotto 0.1.0, while existing Groundhog Debian/Arch bundle outputs share the Groundhog source package version. Arch split packages share pkgver, so overriding pkgver in package_grotto is not a supported decoupling. Preserve the existing bundle pipeline until the owner chooses how release outputs and upgrades should transition; G12 asked for that decision. Component runtime remains Preview 0.1.0. This is separate from rename close-out and is not permission to change Groundhog runtime version.

**acceptance_criteria:** Owner-approved component/bundle version policy, no silent package-manager downgrade for existing bundle installs, release workflow/recipes updated together, upgrade/install tested on target distros, component source/manifest agreement preserved. Standalone Grotto recipes remain usable for fresh installs meanwhile.


## nostrc-u6v55.23 [in_progress] P1 G17 Settings-style UX redesign: Grotto panels as a shared library modelled on GNOME Settings (Users panel), hosted by Grotto now and by Nostr Settings next release
root: nostrc-u6v55 — Grotto Signer UX: premiere Nostr signer for GNOME/Ubuntu (plan 2026-10-12)
why on sheet: ceremony

**description:** Owner feedback after live acceptance (2026-11-03): Grotto is still too complicated, many dialogs don't follow the GNOME HIG, and the overall UX is unappealing. Direction: model the app on the GNOME Settings user panel and similar systems; everything converges with the GNOME integration. Decision: phase it — rebuild identity/app/permission management as Settings-style panels (AdwPreferencesPage/Group/ActionRow idiom, sidebar of panels, HIG dialogs) in a shared library so that Grotto hosts them now and gnome/nostr-settings hosts them next release; Grotto itself trends toward daemon + approval dialog + onboarding. Priority surfaces (owner): approval/review dialog, Home dashboard, Identity detail/Backup. Deliverable of this bead: the design document docs/designs/grotto-settings-style-ux-<date>.md with a HIG audit of all current surfaces, panel architecture + library placement, per-surface mockups/dispositions, migration from the G10 IA, and a sequenced implementation plan with child beads.

**acceptance_criteria:** Design doc merged; owner sign-off on the panel architecture and the three priority surfaces; child beads created for implementation with sizes and dependencies; library placement decided (nostr-gtk vs new lib) with the Nostr Settings hosting path proven by a smoke host.

**notes:** 2026-11-04: first complete draft saved at docs/designs/grotto-settings-style-ux-2026-11-03.md (sections a-g), refining in place. Finding: Control1 approver gate rejects nostr-settings; manager role proposed (owner Q1). Uncommitted; owner signs off.
2026-11-04 design continuation: claimed; found existing complete 841-line a-g draft and saved an in-place revision within first working minutes. Refining current-source evidence, GNOME/HIG references, review complexity and Nostr Settings hosting boundary. No builds, Docker captures, source edits, or closure; smoke-host proof remains a future implementation check, not executed design evidence.
2026-11-04 refined design draft saved: docs/designs/grotto-settings-style-ux-2026-11-03.md (918 lines, all a-g). Covers 14-surface file:line audit, six inspected committed PNGs with stale/G15 provenance, four shared Settings-style panels, new gnome/grotto-panels injected service, priority Blueprint/copy sketches, exact decision-mode semantics (including discard-saved leaving current request pending), G10/test migration, versions and six sized/dependent child-work briefs. Recommendation: manager reads/labels only in Settings; security writes/backup/review hand off to trusted Grotto, not full approver authority. Authoritative owner decision still needed. Verified GNOME/HIG online; one bounded Oracle consistency review and corrections applied. Document-only Python checks PASS: a-g order, six work briefs, all 14 dispositions, balanced fences, reference-link definitions, trailing whitespace; scoped git diff --check clean (file remains untracked). No source changes, builds, Docker, capture, product tests or smoke host executed. All components NO BUMP for this docs-only task; future implementation version decisions in section f.3. No child beads created, commit/push/merge or parent closure; owner signs off. Existing unrelated working-tree/staged changes preserved.
Source-reading method: rpce-jev find-lines used in 15 invocations (40 judgment requests, 331851 input tokens, approximately USD 0.01394); presence 0.61-0.96 directed bounded reads. Partial nss-widgets result was widened to the actual context/toast helper span; no judgment was

**recon pass note:** `2180f7ef`: shared Settings-style panels landed, but required smoke-host proof and remaining implementation/sign-off criteria are not evidenced complete.


## nostrc-u6v55.7.1 [open] P2 G06 physical camera and installed native bunker unit acceptance
root: nostrc-u6v55 — Grotto Signer UX: premiere Nostr signer for GNOME/Ubuntu (plan 2026-10-12)
why on sheet: ceremony

**description:** G06 delivered fixture pipeline and documented native-unit procedure, not physical camera or running systemd user-service proof. Execute docs/testing/grotto-manual-acceptance.md camera and unit steps on supported Ubuntu sessions; also follow apps/grotto/docs/pairing.md operator check.

**acceptance_criteria:** Record physical camera permission allow/deny/busy/no-device and successful QR scan with explicit identity before relay contact; native base/drop-in policy, headless fail-closed and restart-free ConfigureBunker PID evidence on Ubuntu 24.04 and 26.04.

**notes:** Physical-camera/native-user-unit steps B4-B9 in docs/testing/grotto-manual-acceptance.md are NOT RUN; exact G06 apps/grotto/docs/pairing.md operator check is retained, not replaced by the fixture QR pipeline.


## nostrc-u6v55.76 [open] P1 Groundhog's desktop packaging ships a 'grotto' package at Groundhog's version, shadowing real Grotto releases
root: nostrc-u6v55 — Grotto Signer UX: premiere Nostr signer for GNOME/Ubuntu (plan 2026-10-12)
why on sheet: quickwin-decision

**description:** Pre-existing since at least groundhog-v0.12.0-alpha8: packaging/debian-desktop/control (Package: grotto), packaging/rpm/groundhog.spec (%package -n grotto) and packaging/archlinux/groundhog/PKGBUILD (pkgname grotto) build a grotto binary versioned 0.12.1-alpha8, published in the groundhog-v0.12.1-alpha8 release. It sorts above the real Grotto 0.1.1~alpha1 from grotto-v0.1.1-alpha1, so package managers would prefer the wrong one. Decide: drop the grotto binary from Groundhog's packaging and depend on the separately released grotto (>= 0.1.1~alpha1), or version it from GROTTO_VERSION_FULL.

**quick-win pass note:** Choose separate dependency versus independently versioned package.


## nostrc-u6v55.82 [open] P2 Publish snaps to the Snap Store and complete the store listings (owner account)
root: nostrc-u6v55 — Grotto Signer UX: premiere Nostr signer for GNOME/Ubuntu (plan 2026-10-12)
why on sheet: ceremony

**description:** Ubuntu App Center only shows snaps released to the Snap Store; GitHub release .snap assets don't appear. Owner: register/claim snap names (grotto, grotto-daemon, groundhog), release to a channel (edge/beta for alpha builds), upload listing screenshots/icon/banner on snapcraft.io (screenshots are not imported from metainfo), and decide whether CI should publish with a store credential.


## nostrc-u6v55.83 [open] P3 Decide on and submit Grotto and Groundhog to Flathub
root: nostrc-u6v55 — Grotto Signer UX: premiere Nostr signer for GNOME/Ubuntu (plan 2026-10-12)
why on sheet: ceremony

**description:** GNOME Software search on most distros comes from Flathub's AppStream catalogue. Both apps already build Flatpaks. Owner decision: submit (app-id/verified-domain ownership for org.nostr.*, Flathub quality guidelines, flatpak-builder-lint) or host an own Flatpak repo with an AppStream catalogue.


## nostrc-u6v55.9.1 [open] P2 G08: real stock-GNOME 24.04 windowless first-request acceptance
root: nostrc-u6v55 — Grotto Signer UX: premiere Nostr signer for GNOME/Ubuntu (plan 2026-10-12)
why on sheet: ceremony

**description:** G08 code and private-bus/Linux GTK checks are implemented, but this macOS host cannot prove installed-system stock GNOME behavior. Verify the native package in a real stock GNOME 24.04 user session using a disposable identity/profile. Keep this evidence separate from the private-bus/container tests. G12 owns the full release manual matrix; this child tracks G08’s explicit remaining criterion until the owner confirms transfer there.

**acceptance_criteria:** Attach dated stock-GNOME 24.04/platform/package evidence that a first local request needing consent D-Bus-activates grotto-daemon and grotto --gapplication-service without opening management; notification Review reaches the request in one window. Confirm actual portal absence/denial is disclosed and does not block request-scoped activation. No developer keychain or production profile changes.

**notes:** G12 manual handoff is docs/testing/grotto-manual-acceptance.md A2/A6: stock-GNOME 24.04 real-session windowless first request and portal disclosure are explicitly NOT RUN. Kept open; .14.1 tracks the full installed release matrix. Xvfb/layout screenshots do not close this criterion.


## nostrc-v04jd.1 [open] P1 SV-A1: declare porthome/v2/ d-prefix and kinds 30804/10319 upstream; #2412 outreach
root: nostrc-v04jd — [E-sv-interop] Shared-vault interoperability alignment (pre-release)
why on sheet: ceremony

**description:** docs/designs/shared-vault-interop-alignment.md §2 A1. RELEASE GATE. Owner action: posting on a public NIPs PR or comment needs the maintainer's go-ahead; agents may only draft the text. Declare the porthome/v2/ d prefix on kind 30078 and kinds 30804 (grant rumor) and 10319 (private service list), with one paragraph of semantics each. Ask the #2412 authors whether they'll adopt the porthome/v2/* HKDF constants; if not, record the divergence in the SVC related-work section and do NOT add a second derivation path. Fallback if 30804 is contested: move the grant to a regular 1xxx–9xxx kind before release. Code: at most one constant.

**notes:** Sweep 2026-10-29 (fleet-planning/docs/investigations/shared-vault-stack-sweep-2026-10-29.md R1): also register 30804, 10319 and the porthome/v2/ d-prefix in cascadia-nips/registry/event-families.yaml and regenerate bindings. Kind 30078 is already used internally by ownauth, swarmstr, living-library-forge, pstf and metadesk with their own d conventions, so the collision risk is internal as well as #2412.


## nostrc-vbwt [open] P3 Report GLib GTestDBus watcher crash on macOS upstream (sscanf(NULL) at EOF; never kills the test bus)
root: nostrc-vbwt — Report GLib GTestDBus watcher crash on macOS upstream (sscanf(NULL) at EOF; neve
why on sheet: ceremony

**description:** Found in nostrc-oauv. gio/gtestdbus.c watch_parent(): on macOS GLib's g_poll() is select()-based and never reports G_IO_HUP, so when the test process exits the forked watcher treats EOF as a command, g_io_channel_read_line() returns a NULL line and it calls sscanf(NULL, "add pid %u") -> SEGV in strlen. It happens at every macOS exit (seen with GLib 2.90.0) and the watcher never kills registered dbus-daemons, so a test that dies without g_test_dbus_down() leaks its private bus (and anything connected to it). nips/nip55l/tests/test_signer_dbus_contract.c works around it (kills the watcher at exit after tearing down). Report upstream with a minimal reproducer; drop the workaround once a fixed GLib is the floor.


## nostrc-vr1u [open] P2 Crash attributability + rich-media runtime telemetry + stress rig
root: nostrc-vr1u — Crash attributability + rich-media runtime telemetry + stress rig
why on sheet: ceremony

**description:** Ship symbols/build IDs, all-thread symbolicated crash capture; periodic telemetry (RSS, decoded bytes/class, disk-job queue+bytes+age, hydrator/profile/embed pending counts, label-quarantine activations, stale-callback drops); standing ASan+UBSan long-scroll stress with delayed callbacks, tiny budgets, cancellation at every stage, shutdown-with-work-in-flight, synchronous evict_account from subscriber callback, repeated video play/unbind. See investigation report Preventive Measures.


## nostrc-x1u8j [open] P3 fips-ci: exercise FIPS_AEAD_BACKEND=sodium and verify OpenSSL AEAD backend on Windows ARM64
root: nostrc-x1u8j — fips-ci: exercise FIPS_AEAD_BACKEND=sodium and verify OpenSSL AEAD backend on Wi
why on sheet: ceremony

**description:** nostrc-u19cz.2 added -DFIPS_AEAD_BACKEND=openssl|sodium (default openssl) in libfips-core. CI only builds the default, so the sodium path (kept as the reference/fallback) can rot, and the OpenSSL path (pthread key + destructor via winpthreads, private OSSL_LIB_CTX) was not built on the MSYS2 CLANGARM64 Windows job or under GCC -Werror locally. Add one matrix leg (e.g. Linux Debug ASan with -DFIPS_AEAD_BACKEND=sodium running ctest -R '^Fips(Core|Diff)') and confirm the windows job builds/passes FipsCoreAeadTest + FipsCoreAeadResidueTest. Also re-measure the 256-byte OpenSSL/libsodium crossover (FIPS_AEAD_OPENSSL_MIN_LEN in src/noise/aead_primitive.c) on x86_64 (libsodium has AVX2 ChaCha20 there).


## nostrc-x7xgw [open] P2 nostr-homed portable-home sandbox does not compile on macOS
root: nostrc-x7xgw — nostr-homed portable-home sandbox does not compile on macOS
why on sheet: quickwin-decision

**description:** SV-A3 consumer verification on macOS arm64 is blocked: gnome/nostr-homed/src/porthome/nh_porthome_sandbox.c:27 unconditionally includes sys/prctl.h. Configure ENABLE_NOSTR_HOMED=ON, NOSTR_HOMED_ENABLE_PORTHOME_EXPERIMENTAL=ON, NOSTR_HOMED_ENABLE_SYNCD_EXPERIMENTAL=ON, NOSTR_HOMED_ENABLE_VAULT_EXPERIMENTAL=ON and build test_syncd_vault_runtime. Both plain -Werror and UBSan builds fail before test execution. Existing Linux-specific consumer portability issue, outside SV-A3 recipient resolver; no guards weakened.

**quick-win pass note:** nh_porthome_sandbox.c:27,241–242; macOS hardening or explicit unsupported-platform policy needed


## nostrc-xn4b [open] P3 Groundhog: replying in a room with unloaded unread history marks that history read
root: nostrc-xn4b — Groundhog: replying in a room with unloaded unread history marks that history re
why on sheet: quickwin-decision

**description:** W13c keeps unloaded unread messages unread when a room is opened (gh_conversation_mark_read reads only listed messages; W13b review B1). An own message still moves the durable read marker to itself (T-admit, gh-store-conversations.c; 'replying implies having read what came before'), so replying in a room with more than a page of unloaded unread history marks those unread too. The view opens at the top and lists one older page first, so this needs >100 unread in one room. Decide whether an own message should stop at the floor (keep unread_older) or whether the reply semantic stands; either way test it on the executable wiring (tests/app/test_account_store.c --gui).

**quick-win pass note:** Owner must decide reply-implies-read versus preserving unloaded unread history.


## nostrc-yaa1 [open] P3 Groundhog: two devices on one account (Marmot multi-device) is out of scope; record it
root: nostrc-yaa1 — Groundhog: two devices on one account (Marmot multi-device) is out of scope; rec
why on sheet: stale-decision

**description:** W23 (nostrc-7gx7) item 3 asked for two Groundhog devices on one account. Out of scope today: Marmot multi-device is non-normative (marmot-protocol/marmot ideas/multi-device.md, 'Status: idea'; every device its own leaf, a hidden device group, invites to every device). Groundhog refuses to invite its own account (GhMlsService look_up_invitees), looks up one KeyPackage per invitee (the newest, so one device), and has no device group or sibling approval. Two installs on different accounts are covered (groundhog-mls-service; the MDK interop case groundhog-invites-mdk-legacy runs two GhMlsService accounts with separate stores next to MDK). Revisit when the multi-device surfaces become normative; until then the release notes must not claim multi-device groups.


## nostrc-ydtdf [open] P2 Upstream Pango/fontconfig process-exit font caches in Grotto GUI sanitizer workers
root: nostrc-ydtdf — Upstream Pango/fontconfig process-exit font caches in Grotto GUI sanitizer worke
why on sheet: ceremony

**description:** Stock Noble Pango 1.52.1/fontconfig 2.15.0 GUI exit allocations are rooted in match_in_thread, pango_fc_font_map_load_fontset and FcParsePattern. Matched distro debug symbols identify actual allocation paths; no Grotto font-cache ownership. Track narrow Linux ASAN GUI-worker-only LSan exceptions and revisit on upstream updates. Source/evidence will be recorded in docs/reviews/grotto-release-readiness-2026-10-14.md. Not permission for module/wildcard or application suppression; detect_leaks=1 stays enabled.

**notes:** W2 review corroboration (2026-11-04): exact reviewer image nostrc-grotto-g10-linux:arm64 sha256:6ae33ba263ef667f98824bcc4fc0203a05c7b491e684b81e037f61e2723eb1f1 reproduces smoke LSan failure with detect_leaks=1: 52,056 bytes/1,786 allocations; log /tmp/grotto-w2-review-leak-reproduced.log retained. PangoFT2 Build ID ce8823f752d2569546c62307fddbc482e4fa5134 and fontconfig Build ID 80005a450f568b98f575ef85ff92e6122c0e2864 EXACTLY match nostrc-linux-ci:arm64. Mounting only those two matching dependency debug files into the otherwise unchanged reviewer image attributes the stacks and makes the existing three named cache exceptions resolve. All three component sanitizer tests then PASS, including unsuppressed private-bus/admission; log /tmp/grotto-w2-review-leak-attributed.log retained. No suppression added or broadened, no allocator/module/wildcard exception, no detect_leaks disable; this is dependency-symbol attribution, not evidence the upstream caches were fixed. Existing open third-party bead remains open.


## nostrc-z1fb [open] P1 [B5-QR] NIP-46 QR (nostrconnect) login at the GDM greeter
root: nostrc-z1fb — [B5-QR] NIP-46 QR (nostrconnect) login at the GDM greeter
why on sheet: stale-decision

**description:** Implement client-initiated nostrconnect:// login at the GDM greeter per docs/designs/nip46-qr-login-greeter.md. Phases: (0) gnome-shell font/wrapping spike; (1) nip46 lib: build_connect URI, client_await_connect, bunker_connect_to_client; (2) vendored qrcodegen + half-block renderer in pam_nostr.so; (3) NH_IDENTITY_PROVIDER_NIP46_QR + provider_nip46_qr.c + broker display payload + auth.conf parsing; (4) PAM 'qr' choice + render-then-wait; (5) live/pamtester/real-phone proof. Pre-paired bunker path stays intact. 12 maintainer decisions (D1-D12) listed in the design with recommendations.

**notes:** REAL-PHONE SUCCESS 2026-09-22 17:44 UTC: maintainer logged into GNOME at the real GDM greeter by scanning the QR with their phone NIP-46 signer (operator key). gdm-password: authenticate n_bizarro (nip46qr) -> ok; signer transport ba68d819..., get_public_key returned the seeded operator pubkey. Layout feedback: arrangement 'a bit wonky' -> polish follow-up.


## nostrc-z6ps9 [open] P2 Decide credential-bearing AUTH relay path summary policy (G07 review F6)
root: nostrc-z6ps9 — Decide credential-bearing AUTH relay path summary policy (G07 review F6)
why on sheet: ceremony

**description:** Independent G07 review docs/reviews/grotto-g07-approval-security-ux-review-2026-10-13.md F6 is explicitly conditional: auth_relay preserves the exact accepted relay path, with no supported deployment carrying a path credential demonstrated. URI parsing rejects userinfo/query/fragment, but cannot infer whether opaque path text is a credential. Stripping a path would misrepresent the exact AUTH relay; rejecting every non-root path would introduce an unsupported public-URL restriction. Establish supported relay URL/credential shapes and a product contract before changing summary behavior. This is not a claim that paths are token-free. No known private operation body/challenge/custody/pairing argument is copied by the current builder. Keep any implementation narrowly in summary validation plus producer/GUI tests; coordinate with transport URL policy owner. G07 confirmed F1-F5 fixes remain separate.

**acceptance_criteria:** Document supported path-credential semantics/provenance; add a demonstrated credential-bearing-path negative case with fail-closed AUTH review behavior under the agreed contract plus valid public-path/root regressions. Never silently change the exact relay URL. Assess component version impact for any actual behavior change; current investigation/docs-only no bump.


## nostrc-zcll.7 [open] P0 [B6] Prove both-provider real GDM login, lock/unlock, recovery, and fault matrix
root: nostrc-zcll — [B] Proof broker, PAM, encrypted local provider, and desktop UX
why on sheet: ceremony

**description:** Size: M. Desktop acceptance owner. Run installed pinned GDM/PAM/systemd/logind cycles for local and external providers, provider choice, lock/unlock, suspend/resume, unknown/disabled users, route isolation, broker/provider/UI crash, greeter restart, reboot, console recovery and home/logind environment. B owns its redacted traces/recordings and machine-readable case bundle; D alone edits docs/ACCEPTANCE_MATRIX.md and registers tests/packages.

**design:** Final B installed gate; documentation, containers and synthetic pam tests cannot close it.

**acceptance_criteria:** Done only with 100 automated login/logout cycles per provider using cryptographic signers, at least 20 observed approvals for each claimed real external client, zero success in all negative/fault cases, no lingering workers, NSS p95 warm <10ms/cold <100ms on reference VM, local proof login <5s after passphrase excluding deliberate delay, and all external outcomes within 180s. Verify no user bus/home/Secret Service before proof and no automatic keyring/encrypted-home claim. D0, A5, B5 and C real-provider acceptance must exist; missing GDM lab or mock-only run keeps open.

**notes:** B6 nip46-at-greeter CLOSED 2026-09-22 (merge 9e9a8753): both providers now proven at the real gdm-password stack + live greeter — local-vault (earlier) and NIP-46 (QR via nostrconnect over nos.lol; pre-paired bunker via the one-time bundle over sharegap: authenticate (nip46) -> ok). Remaining for full B6: lock/unlock fresh-screen reauth + fault matrix.

**recon pass note:** `9e9a8753`: real-GDM provider login landed; lock/unlock reauth and fault matrix remain.</assistant>
