# FIPS signing route: focused critique

Date: 2026-12-18. Reviewed: `docs/plans/fips-signing-route-2026-12-18.md` (plan) against the generated response in `prompt-exports/oracle-plan-2026-12-18-180353-plan-fips-signing-ro-4cd8.md` (export, from line 112). The section 2 user decisions are settled and not questioned here. Spot-checks were limited to the seams named below. No builds or tests were run.

## Scope and fidelity

The plan carries over the export's implementation content faithfully. Every contract, bound, deadline, ownership rule and test item from the export appears in the plan, mostly in more concrete form. The "nothing else was dropped" claim in plan §10 holds.

Spot-checks confirmed these plan references:

- The bunker deferred-request and completion code is in `nips/nip46/src/core/nip46_session.c`.
- `signet/src/relay_pool.c` exists.
- `fips_node_abi_version()` is declared at `fipsd/include/fips/node.h:89`.
- The Grotto GUI target does not link `grotto_bunker_core`.

The findings below are gaps, contradictions and design corrections.

## Findings

### Under-specified seams and contradictions

**1. The reply-sink type has no owner, and the plan's rules contradict each other.**

- Plan §4.4 adds `nostr_nip46_bunker_ingest_event(session, …, reply_sink)` to `nip46_bunker.h`.
- Plan §4.2 has the FIPS adapter create the sink and hand it to the ingress callback.
- Plan §4.3 forbids FIPS headers in the core.
- Plan §4.5 has Signet complete the same sink without a core bunker session.

So the sink must be a core-declared, transport-neutral type, but neither the plan nor the export names it or defines its operations.

Correction: in W1, declare an opaque `NostrNip46ReplySink` in a core header that does not depend on the bunker session (for example `nip46_envelope.h`). Give it a small vtable:

- `deliver`: takes ownership of the serialized bytes and returns enqueued or refused;
- `ref` / `unref`;
- `cancel`;
- a one-shot accepted/failed notification.

The adapter implements it. Both `ingest_event` and Signet's private entry point consume it. Without this, W1 cannot land "with no FIPS dependency" while W2 still compiles against it.

**2. The plan gives two different owners for the Grotto profile-guard check.**

- Plan §4.7 says "W5 must find it or drop the requirement".
- Plan §10 says it is "kept as a requirement to locate in W4".

W5 is a review-only gate with no Grotto code ownership, so the item would have no implementer there.

Correction: assign it to W4 and add it to W4's done-when.

**3. Core-session synchronization is left conditional when it needs a decision.**

Plan §4.4 says "*If* the core session needs synchronization for concurrent relay and stream ingress…". Stream workers will call `ingest_event` concurrently with the relay thread on the same core bunker session, so the answer decides whether W1 adds a lock and where.

The wrapper side is already safe: `request_cb` in `nostr-gobject/src/nostr_nip46_bunker.c:112-119` uses atomic queue accounting and a generation check, so it tolerates off-thread invocation. The unknown is the core session's own request-construction state.

Correction: make this a named W0 output (the state and locks touched by relay ingress, plus the resulting decision), not a runtime "if".

**4. A duplicate static NIP-46 core may sit across the wrapper/adapter boundary.**

- `nostr_nip46_core` is a STATIC library (`nips/nip46/CMakeLists.txt`).
- The shared `nostr_gobject` DSO embeds it through `nostrc_link_archives` (`nostr-gobject/CMakeLists.txt:279-283, 335`).
- `grotto_bunker_core` also links `nostr_gobject` and `nostr_nip46_core` directly (`apps/grotto/CMakeLists.txt:385-389`).

The plan gets the session from `gnostr_nip46_bunker_get_session()`, which is created by the DSO's copy. It then calls the new `nostr_nip46_bunker_ingest_event` and the adapter from the executable. On macOS's two-level namespace those calls can bind to a different copy of the core, with separate file-static state such as locks or registries. The same applies to clients that reach a session through `gnostr_nip46_client_get_session()`.

Plan §5 ("link the adapter into the daemon and `grotto_bunker_core`") and the "no bump for `nostr-gobject`" row assume this does not matter.

Correction: in W0, establish which copy owns each session and the binding rule for new symbols. If the new core symbols must be called through the DSO's copy, `nostr-gobject` needs to export them. That makes it a changed component with its own SemVer row, which contradicts plan §5's "Not changed" list.

**5. Client-side attach ordering against `GNostrNip46Client` is unverified.**

Plan §4.3 adds that apps holding a `GNostrNip46Client` can reach the session through `gnostr_nip46_client_get_session()`. Attach must happen on a fresh session *before* `nostr_nip46_client_connect()`. If the wrapper creates and connects the session inside a single call, a GObject consumer has no window to attach in.

Correction: verify this against `nostr-gobject/src/nostr_nip46_client.c` in W0. If there is no window, change the claim to "raw C sessions only" (open question 4 already defers GObject convenience).

**6. Signet's serialization mutex is missing a main-loop rule.**

Relay ingress runs on the daemon main loop. A stream worker holding the new mutex through custody therefore stalls relay handling and management for that duration. Plan §4.5 asks to verify lock order but not the more likely hazard: the decision path calling anything that needs main-loop dispatch while a stream worker holds the mutex. That would deadlock.

Correction: add this to W0's done-when: "no call inside the decision path requires main-loop iteration or a synchronous invoke". Test a stream request concurrent with a relay request and with SIGHUP.

### Simpler design available

**7. Grotto ties the node's lifetime to the bunker run, and the plan doesn't state the cost.**

Code facts:

- `bunker_service_start()` stops any existing run before starting (`apps/grotto/src/bunker_service.c:683`).
- Setting an empty relay list stops the bunker (`:1069-1070`).

So an explicit restart, or removing the last relay, destroys and re-creates the FIPS node. That drops live streams and requires the serial lifecycle worker plus the stop-during-start race handling in plan §4.6.

Design facts: the profile is immutable and restart-only (§4.7), and only one node may exist per process.

Correction: the daemon creates the node lazily, off-context, on the first enabled run, and keeps it until process exit. Each bunker run owns only the *listener*, which is cheap and synchronous. The serial worker then reduces to a one-time start plus a join at exit. "Stop during node startup" happens only once, and a replacement node can never overlap a prior one.

This keeps the user's in-process embedding decision and every authorization rule.

**8. The `ack_published` → `reply_delivered` rename is optional churn (nit).**

The callback signature already carries a route-neutral `accepted` flag. The rename touches the pairing-confirmation hot path without changing behaviour. Keep it only if W4 already edits those lines.

### Requirements absent from both documents

**9. Pending approvals can starve the worker pool.**

- Each listener has 8 stream workers, at most 2 per mesh peer.
- An admitted request may hold its stream for 300 seconds while policy runs.

Four mesh identities, each sending two unpaired `connect` requests that need Grotto's approval UI, can occupy every slot for five minutes and lock out already-paired clients. Mesh peer ACLs are optional, and the plan places no limit per NIP-46 author.

Needed:

- either a cap on post-verification streams per NIP-46 author;
- or a separate, smaller pool for requests awaiting approval;
- or a shorter deadline for unpaired `connect`.

Add a test where paired signing succeeds while 8 approval-pending streams exist.

**10. Grotto's relay prerequisite is not stated as FIPS behaviour.**

- `bunker_service_start()` rejects an empty or invalid relay list.
- The FIPS start is placed after `transport_ready()` and the relay listener start.
- A failed relay listen sets the ERROR state ("Failed to start bunker listener").

So a daemon that starts during a relay outage, or with a bad relay set, never serves FIPS. The plan only covers outages after the listener is running.

Needed: state this explicitly in §4.6 and `DAEMON_DEPLOYMENT.md`, and add an 8.4 test for relay-listen failure at start.

**11. Client success and server confirmation can disagree.**

The plan doesn't define whether a client RPC returns before or after its receipt write. If the receipt write fails after `connect` succeeds locally:

- the client believes it is paired;
- Grotto leaves the admission pending and unconfirmed;
- Signet has already consumed the token.

Neither document defines what happens to the pending Grotto admission (expiry, or reuse by a retried `connect`) or how long a following RPC waits in the "pairing waiter queue".

Needed: specify the order (recommended: report success to the caller only after the receipt write completes or fails, with a failed write mapped to a transport error). Also bound the waiter, and test it.

**12. Signet's Meson build may lack a dependency for the adapter.**

When `signet_enable_fips=true`, `nip46_fips.c` is compiled from Meson. It includes core headers that rely on the CMake-generated `nostr/nip46/export.h` (`nostrc_library_visibility`). The plan names the prebuilt `.a` under `nostrc_build_dir`, but not the generated-header include path or the export macro the adapter's own public symbols need in a non-CMake compile.

Needed: list these in W3.

## Questions that would change the design or order

**Q1.** Does the core bunker session have state that relay ingress mutates off-thread today (finding 3)? If so, W1 grows a locking change that every NIP-46 consumer sees, and it should land and soak first.

**Q2.** Which copy of `nostr_nip46_core` owns wrapper-created sessions (finding 4)? If it is the DSO's copy, `nostr-gobject` moves into scope with a version bump, and W1 gains a nostr-gobject export step before W2–W4.

**Q3.** Should the Grotto node outlive individual bunker runs (finding 7)? This changes W4's lifecycle design and the size of its test matrix.

**Q4.** Is a Grotto `bunker://` offer secret single-use? If so, the lost-receipt case in finding 11 strands a client that holds a consumed secret. That decides whether a pending admission must accept a retried `connect` from the same author.

**Q5.** Does Signet serve more than one remote-signer identity per daemon? Plan §4.5 passes a single "startup bunker identity" as the expected `p` recipient. Multiple identities would need recipient-keyed dispatch in the stream entry point.

## Recommendations

1. Add findings 1, 3, 4, 5, 6 and Q5 to W0's done-when. Their answers gate W1's API shape.
2. Fix the W4/W5 contradiction (finding 2), and add to W4 the node-lifetime decision (7), the relay-prerequisite statement (10) and the pending-admission semantics (11).
3. Add the per-author or approval-pool limit (9) to §4.8 and its test to §8.2 and §8.4.
4. Add the Meson header and export dependency (12) to W3.
