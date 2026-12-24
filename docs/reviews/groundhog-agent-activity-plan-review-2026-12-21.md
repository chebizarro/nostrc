# Review: Groundhog Agent Activity plan (2026-12-21)

## Context and scope

Reviewed `docs/plans/groundhog-agent-activity-2026-12-21.md` against the context_builder export's generated plan (`prompt-exports/oracle-plan-2026-12-21-142002-plan-groundhog-agent-c6c9.md`, from line 106), the client brief and the frozen profile in `openclaw-nostr`. The settled user decisions are not reopened. Spot-checks: `gh-nip17-inbox.{c,h}`, `nips/nip44/src/core/nip44_padding.c`, `gh-nip46-session.c`, `CMakeLists.txt`, `gh-store.h:830` and `dm-wire.json`.

## Findings

### 1. Verified corrections

- **Advertisement tag (`"1"` added): correct.** Profile §1 (`['agent_activity','1',mode]`), brief §3 and both fixture `request` rumors carry `["agent_activity","1","summary"|"summary+live"]`. Outbox tests should assert byte-equality against those fixture request tags.
- **65,536-byte gate: the direction is correct, but the number is wrong.** `GH_NIP17_MAX_PLAINTEXT` is 65535 and is enforced on the seal (`gh-nip17-inbox.c:263`) and on the rumor (`:383`), so a 65,536-byte rumor can never arrive, and dropping the export's release gate is right. However, the "~48–49 KB" figure in §5.3 ignores NIP-44 padding (`nip44_calc_padded_len`: in the 32–64 KiB range, chunks are 8192 bytes).
  - **Local signer:** with a 343-byte seal envelope, the largest rumor that fits is **40,960 bytes**. A 40,961-byte rumor pads to 49,152, which gives about 65.6 KB of base64, larger than 65,535.
  - **NIP-46 remote signer:** decrypts are sent to the remote signer as a `nip44_decrypt` request (`gh-nip46-session.c`). That request is itself NIP-44 plaintext, so the seal must stay under about 40,960 bytes, and the largest rumor that fits is about **28,672 bytes**.

  Both limits are well above the 8 KiB emitter budget, so neither blocks delivery. Fix §5.3 and the §11 unwrap-round-trip row:
  - Make the boundary depend on the signer backend: 40,960 for local, about 28,672 for NIP-46.
  - The over-boundary case cannot be produced as a genuine wrap, because `nip44_encrypt` refuses it. Test it with a hand-built over-cap seal that the inbox's `bounded()` check rejects, plus a check that the sender-side builder refuses to build it.
  - Keep the export's per-layer point for the signer RPC only.

### 2. Export content missing or weakened

- **Pinned Marmot examples are not tested.** The export said to read and transcribe the pinned Marmot document into test tables. Profile §6 says "the codec must be verified against the pinned examples", and `src/__fixtures__/agent-activity/marmot/` exists. The plan only says "if they are vendored" (§4.3), and the §11 Marmot row never uses them. Vendor them with `marmot/LICENSE` in item 0, and make passing them a done-when criterion for item 6.
- **Live layer structure is left open although the sources settle it.** §8.3 and §13 say to "verify the exact live layer structure". Profile §2 settles it: 21059 → kind-13 seal → 1201/1009 rumor, recipient-only, with no self copy. The concrete work is that `parse_signed(wrap_json, 1059, …)` hard-codes the outer kind (`gh-nip17-inbox.c:226`), so the live entry point must parameterize it. It must also reject live rumors authored by the account, since there is no self copy. Remove this item from the open dependencies.

### 3. Contradictions, incorrect sequencing and under-specified seams

- **The version bump is in the wrong item.** Items 1–3 land together, ship schema v17 (a storage-format change) and render durable activity that an operator can force with `rich`. That makes them user-visible. The bump to `0.15.0` sits in item 4. AGENTS.md requires the version update to land with the change, so move the bump (CMake `project(… VERSION 0.14.0)`, the manifest and the packaging copies) into the items 1–3 landing.
- **Live reasoning is keyed per turn, but the profile keys it per root.** §8.4 keeps "one current full snapshot per authenticated DM turn key". Profile §2 says reasoning has "one root per segment" and that a turn can contain several segments. With a turn key:
  - segment 2's `v=1` root would lose to segment 1's `v=3` revision and be dropped as an older snapshot;
  - segment 1's `done` watermark would suppress segment 2.

  Key both the snapshots and the watermarks by `(room, author, root_id)`, using the §3 winner rule.
- **Live provisional revisions are not specified.** Roots are often lost: they arrive before EOSE, are dropped when the queue saturates, or are sent while a URL was not ready. Decide whether a 21059 `1009` with no root is shown provisionally. It probably should be, because a full replacement is self-contained, and its watermark keying must match the decision.
- **Live row placement and ownership are not specified.** The profile shares `seq` across carriers within a turn. The plan does not say where the "Thinking…" row goes in the merged timeline, or how `GhTimeline` reaches `GhAgentLiveInbox`'s per-room feed, given that `GhAgentActivityModel` is owned by `GhConversationStore`. Name the owner, the lookup API, and the slot rule (the turn's `seq` order, after the turn's anchor).
- **The tool no-regression fold is ambiguous.** "A higher-ranked nonterminal snapshot cannot undo a terminal state" leaves open whether the title, detail and duration still come from the nonterminal snapshot. Specify that if any eligible snapshot is terminal, the highest-ranked terminal snapshot wins outright; otherwise the highest-ranked snapshot wins. Two terminal snapshots are decided by rank.
- **"Spinner only within the live session" (§6.4) is not defined.** The plan also bans timeouts, so this needs a non-timer definition. Proposal: an unterminated turn shows a spinner only if its latest snapshot was admitted after the current DM inbox subscription's EOSE in this process. Anything from replay or pre-EOSE backfill is historical and shows as not running. That uses the catch-up/live boundary AGENTS.md already requires.
- **The per-type state matrix is invented.** §7.1.3 says to check "kind/type/state combinations". The profile defines the six item states and the enums for tool `kind` and plan entry state, but no per-type state matrix. Validate only those enums. A per-type matrix would drop valid input from the frozen emitter.
- **Unstated validation choices.** Decide each of these explicitly and add a mutation test for it:
  - whether `harness` must equal `openclaw` (the profile says it does);
  - the allowed `cut` field names (`text`, `plan`, `entries`, `command`, `path`, `query`);
  - whether JSON `null` values in `body` are rejected (the profile says absent fields are omitted, not written as `null`);
  - whether forbidden tool keys (`output`, `cwd` and so on) are ignored or reject the event.

### 4. Content the task doesn't need, or a simpler design replaces

- **Joining words and requests (§7.1.4, and kind-9 `turn` in §9) has no consumer.** Rows are anchored at the root's chronological position (§6.3), words stay in their chat position, and no grouped container is rendered. The only thing that depends on turns is outcome-unknown, which needs the turn *item's* terminal state; that is already indexed by `(request_id, turn_id)` in the ledger. Message rows have no `turn` column or index, so the join would also need a new message-tag query.
  - Correction: keep `turn` and `activity_request` as reducer context, and drop the join with words and the request from Phases 1 and 3. Brief §7 calls this rendering non-normative.
- **One-time rejection recovery (§7.4) costs more than it recovers.** It can only recover 1201/1009 wraps that an operator force-sent before the upgrade, inside the bounded backfill window. To do that it needs:
  - a marker table;
  - ordering after the legacy-file import;
  - a DM checkpoint rewind;
  - re-decrypting every rejected wrap in the window, which means remote-signer round-trips for NIP-46 accounts.

  Brief §5 accepts partial history ("render whatever you have"). The simpler design: drop §7.4 and the `agent_activity_upgrade` table, and only stop recording `UNSUPPORTED_KIND` for 1201/1009 from now on. If the owner wants recovery anyway, keep it, but cap the signer load.

### 5. Gaps in both the export and the plan

- **Live reasoning with a remote signer.** Each live snapshot needs two signer decrypts. Over NIP-46 that means relay round-trips, which may need user approval. With one operation chain in flight and a 15-second TTL, snapshots will often expire or saturate the queue, and the user may see repeated approval prompts. Readiness ("signer can service unwraps") needs a concrete signal and a rule for each signer backend.
- **Testability of the merge.** The placement and merge algorithm (same-second partitioning, provisional anchors, re-anchoring when the root arrives) lives in `GhTimeline` inside `gh-conversation-view.c`. Its only planned coverage is the UI test, which needs a display and exits 77 without one. Factor the projection into a GTK-free unit with headless tests, and keep the UI test for binding and accessibility.
- **Cancellation at unbind.** The plan says to defer admission when no store is bound. It doesn't say what happens to a durable unwrap still in flight when the account unbinds and rebinds (same account, new store generation). Tag it with the store generation, as the live path already does, and drop it on mismatch.
- **Display of a cleared plan.** The profile clears a plan with `cancelled`, empty entries and "Plan cleared", and a later plan starts a new row. Specify whether a cleared plan row collapses, hides or shows the fallback.

## Questions that would change design or order

1. Should `summary+live` be advertised for NIP-46 accounts, or only when a local signer is used? The answer changes the readiness inputs and the Phase 2 tests.
2. Keep or drop §7.4 rejection recovery? Dropping it removes a migration table and the checkpoint-rewind work from item 2.
3. Should a 21059 revision without its root be shown? This decides the live keying and the mutation tests.
4. Is `harness ≠ openclaw` invalid, or accepted for forward compatibility?
