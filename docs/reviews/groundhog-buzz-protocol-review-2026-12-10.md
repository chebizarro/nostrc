# Nostr protocol audit — Groundhog Buzz Workspaces

Scope: `git diff 5399de531..HEAD -- gnome/groundhog/src` on `task/buzz-w16-release`, with the changed tests used for verification. The review traced the app/UI entry points through Workspace, NIP-29, network/relay and store code. It checked polling and close timers, frame handling, backfill and filters, replay and idempotency, durable queue semantics, and capability negotiation. The relay comparison uses Buzz `88e740075fea7a088ade2eb8abd8ee4f1444e2a4` (0.3.0).

## Findings

1. **Presence snapshot request rejected by Buzz — medium (E/H), fixed.** `gh-buzz-http.c:gh_buzz_http_presence_async` sent the kind-40902 filter as a JSON object. Buzz `crates/buzz-relay/src/api/bridge.rs:1839–1841` parses `/query` as an array; the membership-enforced relay returned HTTP 400, although live presence worked. Groundhog now sends a one-filter array with the same bounded author set and signs those exact bytes. The relay fixture requires the array and checks that `limit` matches the author count. The real relay then returned the initial snapshot and a signed kind-20001 row for an online member.
2. **Terminal AUTH-related `CLOSED` held a batch slot — medium (C/D), fixed.** `gh-nip29-service.c:on_scope_update` used the reason prefix to decide whether the batch was still catching up. A terminal `auth-required:` close (for example, after local signer failure) could leave a slot occupied indefinitely. It now keeps the slot only when `auth_retry_pending` is true; EOSE and terminal failures release it.
3. **Recoverable `CLOSED` ended stream thread reads — medium (C/D), fixed.** `gh-nip29-service.c:thread_scope_update` cleared a partial page and awaited a retried REQ only for forums. Stream replies use the same Workspace AUTH flow. The handler now discards the interrupted page and waits for the authenticated reply for either channel type; terminal `CLOSED`, disconnect, and incomplete EOSE still fail the read.

No new issue was filed: the verified source findings fit the local fixes. Existing limits remain tracked in `nostrc-dsdu3.19`, `nostrc-dsdu3.20`, and `nostrc-dsdu3.21`. The macOS CTest run covers the affected Buzz and NIP-29 suites; the two AUTH ordering cases above were found by source inspection, not separately forced against Buzz.

## Good patterns and boundaries

- `gh-relay-scope.c:gh_relay_scope_event` authenticates before delivering Workspace events, verifies event IDs and signatures, and deduplicates delivery. It keeps stored events separate from live events and propagates incomplete backfill. `gh-relay-publish.c:gh_relay_publish_ok` correlates AUTH and publish OK separately. An acknowledged command does not itself change membership or DM visibility.
- `gh-buzz-workspace.c:scope_update` gates admission on authenticated EOSE, pins relay authority for roster and membership snapshots, and reconciles named channels from live membership notices. A claim POST is followed by fresh WebSocket admission. Discovery waits on protocol frames or cancellation, not elapsed time.
- `gh-nip29-service.c` builds channel-scoped filters and overlaps the resume cursor for deduplication; a partial backfill cannot advance that cursor. Search is channel-scoped and ends at EOSE without admitting hits as history. Managed rooms check durable state within the relay/room scope; edits, deletes and votes are folded from verified evidence.
- Presence expiry and heartbeat serve presence policy, not delivery polling. `gh-buzz-read-state.c` refreshes from admission, membership, focus, live messages and intent outcomes; `Retry-After` is a one-shot backoff. Read-state sync requires an advertised `buzz_v1` capability. Workflow attribution verifies the relay's pinned signing key.

## Real-relay verification

The local relay was built offline from `/Users/bizarro/Documents/Projects/Third Party/buzz`, without writing to that checkout. It used disposable PostgreSQL 17 and Redis 7 data under `build-buzz-w16/`, membership enforcement, and `BUZZ_V1_ENABLED=true`. Groundhog's real service, store, HTTP and WebSocket transport used two isolated accounts and a test signer that produced real signatures. No relay double handled these requests. The final run confined egress and verified all relay listeners were on loopback; a launch-only bind interposer confined Buzz's hard-coded wildcard auxiliary listeners. An initial diagnostic run had a wildcard health listener, which was stopped; the final run verified the corrected listeners. All smoke processes and containers were stopped and the database and relay data removed.

| Step | Result | Evidence |
|---|---|---|
| Probe and AUTH | Pass | A reached `READY`; B reached `READY` after fresh AUTH following the claim. |
| Non-member refusal | Pass | B reached `INVITE_REQUIRED` before admission. |
| Invite mint / claim | Pass | A minted, B claimed, then B gained authenticated access. |
| Channel create / join | Pass | Correlated OK and verified snapshots; both rooms became live. |
| Send / receive | Pass | A got OK; B projected the received message. |
| Thread reply | Pass | OK and matching parent in the peer's projection. |
| Edit | Pass | Strong head lookup, OK and changed content at the peer. |
| Reaction | Pass | OK and peer reaction aggregate changed. |
| Delete | Pass | OK and message removed from the peer projection. |
| DM open / hide | Pass | Open returned a verified DM; hide finished on visibility confirmation. |
| Media upload / download | Not run | No local S3-compatible service or cached image; no substitute was used. |
| Presence | Pass | Initial snapshot available, peer observed a live pulse, and snapshot contained a verified signed row. |
| Search | Pass | B received the matching result. |
| Forum post / comment / vote | Pass | Relay OK for all three operations. Peer UI/tally not exercised in this smoke. |
| Roster add / role / remove | Pass | A observed signed role updates; B lost Workspace access on removal. |
| Read-state sync | Pass | With `buzz_v1` enabled, the read-through anchor appeared in the server projection. Cross-client UI not exercised. |

The owner still needs a human desktop walkthrough: onboarding and signer approvals, invite/policy/refusal and reconnect UX, channel and DM navigation (including compact Back and focus), send/react/delete through the composer and menus, presence/typing defaults and disclosures, authorized and revoked media against a relay with S3 storage and enforcement, and both directions of cross-client read-state with `buzz_v1` on plus local fallback with it off. Check forum display and workflow attribution, not the deferred workflow controls. Run the integrated suite after `nostrc-dsdu3.18` lands and confirm the upstream schema number before authorizing a merge to `master`.
