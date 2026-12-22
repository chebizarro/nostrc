# Groundhog Agent Activity (Private Agent Activity v1): Plan

## 1. Goal

Make Groundhog (`gnome/groundhog`) a conforming client of the OpenClaw "Private Agent Activity v1" DM profile:

- advertise `agent_activity` on outgoing NIP-17 kind-14 rumors;
- receive, validate, reduce, persist and render durable kind-1201/1009 activity rows (turn, tool, plan) inside kind-1059 gift wraps;
- render memory-only live reasoning from ephemeral kind-21059 wraps;
- bring the existing Marmot (MLS) agent-activity path up to the same turn/tool/plan item vocabulary, with a separate reducer that follows Marmot rules.

**Sources (outside this repo, in `/Users/bizarro/Documents/Projects/openclaw-nostr/`):**
- Client brief: `docs/designs/agent-activity-client-brief-2026-12-20.md`.
- Normative frozen profile: `docs/nips/private-agent-activity.md`.
- Wire vectors: `src/__fixtures__/agent-activity/dm-wire.json` and `README.md`.
- Emitter rollout status: `docs/plans/agent-activity-over-dms-2026-12-20.md` §7.3.

**This is a plan only.** Implementation belongs in a build/orchestration run.

## 2. User decisions (2026-12-21, up-front interview)

1. **Scope:** durable `summary` rows **and** `summary+live` reasoning, phased in this one plan: durable DM first, live reasoning second, Marmot third.
2. **Advertisement:** add the tag to **every outgoing kind-14 rumor**, gated by one app setting. There is no per-contact agent flag. Advertise `summary+live` only while the account's live 21059 subscription is ready; otherwise advertise `summary`.
3. **Marmot:** upgrade the Marmot path to the turn/tool/plan vocabulary. It gets its own reducer (profile §6 rules), and rendering widgets are shared.
4. **Persistence:** persist validated durable 1201/1009 events in the per-account SQLCipher store, excluded from unread, preview and notifications. Reasoning is never persisted.

**Planning defaults set after the design critique** (`docs/reviews/groundhog-agent-activity-plan-review-2026-12-21.md`). Each one is easy to revisit; §14 lists them:
- `summary+live` is advertised only for accounts with a **local signer**. NIP-46 accounts advertise `summary`.
- There is **no one-time recovery** of 1201/1009 wraps that pre-upgrade builds rejected.
- A live 21059 revision without its root **is shown provisionally**.
- `harness` must equal `openclaw` exactly, as profile v1 requires.

## 3. Summary of the approach

- **Activity is a sidecar, not chat.** Keep activity out of `GListModel<GhMessage>`. Persist authenticated durable events in a new SQLCipher ledger table (schema v17) and reduce them into stable `GhAgentActivityItem`s. `GhTimeline` merges those items into the existing GTK timeline.
- **Two reducers, shared presentation.** DM and Marmot get separate GTK-free reducers and share the presentation layer.
- **Reasoning has its own path.** It uses its own kind-21059 `limit:0` subscription and never touches the message store, diagnostics or call signalling.
- **Advertisement is mode-driven.** New outgoing kind-14 rumors carry `summary` or `summary+live` according to the app preference and the current account's live readiness.

## 4. Background: protocol facts

### 4.1 Brief essentials
- **Carriers:**
  - Durable activity uses unsigned NIP-59 rumors of kind **1201** (root) and **1009** (full-replacement revision), sealed (kind 13) and gift-wrapped (kind 1059) exactly like kind 14.
  - Live reasoning uses **ephemeral kind-21059** wraps.
  - The agent's words remain ordinary kind-14 DMs and may carry `["turn","<uuid>"]`.
- **Advertisement:** exactly one inner tag on every kind-14 sent to an agent:
  - `["agent_activity","1","summary"]` when you render durable rows;
  - `["agent_activity","1","summary+live"]` when you also hold a live 21059 subscription.

  The tag is never placed on the outer wrap. It is per message, so the agent never caches it. Duplicate or malformed tags count as no advertisement. In multi-party DMs only the triggering sender can advertise; plain output in a group is expected. The operator can force `plain`/`rich` per contact, so a missing advertisement doesn't guarantee plain output.
- **Shared inner tags:** `p` (roster excluding author), `v`, `state` (`running|waiting|done|failed|declined|cancelled`), `title`, `harness`=`openclaw`, `item_id` (opaque, **not** a merge key), `seq`, `turn`, `activity_request` (triggering kind-14 **rumor** id), `fields` (JSON `{"type","body"}`), `e` (1009 only, exactly one, the **root** id), optional `cut`, and `live_until` (reasoning only). `content` is standalone fallback text.
- **Item types:**
  - `turn {started_by, duration_ms?}`;
  - `tool {kind, name, command?|path?|query?, duration_ms?}`, where `kind` ∈ `command, edit, read, search, fetch, mcp, subagent, other`, detail is clipped at 300 code points, and `output`/`changes`/`input`/`cwd`/`exit_code`/error text never appear;
  - `plan {entries:[{text,state}], text?}`, with entry state ∈ `pending, running, done`, ≤15 entries of ≤160 code points; a clear is `state=cancelled` with empty entries, and the next plan starts a new row;
  - `reasoning {}`, where the text is only in `content` (≤2 KiB) and it only arrives on 21059.

  Unknown types and invalid formats are ignored on the DM path.
- **Security (normative):**
  - Activity is display data only. It is never chat input, instructions, a control or an approval.
  - Never re-expand, link-preview or auto-fetch tool paths/URLs.
  - Never leak `turn`/`item_id`/`activity_request` outside the encrypted layer (analytics, logs).
  - Reasoning is memory-only, and its TTL is enforced.
- **Out of scope in v1:** controls (Marmot 1202 actions, approvals, cancel), tool output and diffs, token streaming of words, and public capability discovery (NIP-89).

### 4.2 Frozen profile: stricter or additional client rules
- **Tag grammar:**
  - Exactly one each of `v, state, title, harness, item_id, seq, turn, fields, activity_request`.
  - `v`/`seq` are canonical decimal: no sign, whitespace or leading zeros, and ≤ 9223372036854775807. Compare them exactly.
  - `activity_request` is exactly 64 lowercase hex characters.
  - Absent fields are omitted, never `null`.
- **Roots and revisions:**
  - A root has `v=1` and no `e`. A replacement has exactly one unmarked `["e", rootRumorId]` naming the root, not the previous revision.
  - Discard revisions inconsistent with the root's author, roster, turn, request, type or item_id.
  - Tool states cannot regress after terminal.
- **Roster:** inner `p` tags enumerate the admitted recipients once each, excluding the author. All durable copies carry the same rumor and the full delivery roster.
- **Negotiation:** exactly one three-string tag on the current authenticated request. Unsupported versions or modes count as no advertisement. Negotiation is neither authorization nor model input.
- **`cut`:** `["cut", field, count]` at most once per field, with count a decimal **string**. Counted fields:
  - `text` counts `content`;
  - `plan` counts original UTF-8 bytes summed over shortened steps;
  - `command`/`path`/`query` count original field bytes;
  - `entries` counts omitted steps.
- **Live carrier:** 21059 → kind-13 seal → 1201/1009 rumor, recipient-only, with no self copy (profile §2).
- **Live:** `live_until` is a singleton decimal-seconds tag on every live snapshot, including the empty `done` end marker. Ignore already-expired arrivals. An expiring 1059 is not a substitute for 21059. Reasoning is a 2,048-byte prefix ending at a code-point boundary.
- **Sizes:** the emitter budget is 8,192 bytes per whole rumor. Clients must not reject by size alone and "support serialized rumors up to 65,536 bytes". Larger valid items need not render. §5.3 records a transport discrepancy in this number.

### 4.3 Fixtures
- `dm-wire.json` (MIT, locally authored in openclaw-nostr) has `profileVersion: 1` and `attempts[]`. Each attempt has `toolDetail`, `request`, `vectors[]` and `words`.
  - Attempt `label` (request advertises `summary`) has 4 vectors: `turn-root`, `tool-root`, `tool-revision`, `turn-terminal`.
  - Attempt `summary` (request advertises `summary+live`) has 7 vectors: `turn-root`, `tool-root`, `reasoning-root`, `tool-revision`, `plan-root`, `reasoning-end`, `turn-terminal`.
  - That is **11 valid vectors (9 durable, 2 live), 0 invalid.**
- Each vector has `name`, `outerKind`, `wrapTo[]` (recipient+self for durable, recipient only for live) and `rumor{id,pubkey,created_at,kind,tags,content}`. Outbox tests assert byte-equality of the advertisement tag against the fixture `request` rumors.
- There are **no private keys, wraps or expected reducer states.** Unwrap tests must generate envelopes with disposable keys, invalid cases come from mutating valid vectors, and expected reducer state must be written in the tests.
- The two upstream Marmot fixtures (`src/__fixtures__/agent-activity/marmot/`) carry their own MIT notice. Profile §6 says "the codec must be verified against the pinned examples", so **they are vendored** in item 0 with `marmot/LICENSE` and pin provenance, and they drive the Phase-3 tests.
- §7.3 of the emitter plan records loopback delivery only, not real-client or live-host qualification.

### 4.4 Marmot differences (profile §6, pin `2f213a42850c67d60b731e7b6a6c2161bdc13956`)
- **Revisions and expiry:**
  - Revision winner: highest `v`, then greater `created_at`, then greater ID (same as DM).
  - Same-second timeline order uses **session-scoped** root `seq`, then ID. DM uses turn-scoped `seq`.
  - Roots and versions expire independently. Edits don't resurrect expired roots, and `v` may continue on a new root.
  - Recompute after convergence withdrawal.
  - There is no DM stale-tool rule.
- **Unknown types:** readable unknown types or mismatched bodies render **generically** on Marmot.
- **Clipping:** the 65,536-byte send limit drops `native`/`left_out` first, then clips output/diffs keeping both ends with `cut`, and may use a `too_large` stand-in.
- **Words and tags:**
  - Words are inner kind **9** with `turn` and `phase=commentary`.
  - There is no `p`, `activity_request`, `agent_activity` or `live_until`, and no NIP-59 encapsulation.
- **Controls:** 1202 controls exist. `settles`/control ownership is unchanged, and Groundhog keeps them display-only.
- **Policy and reasoning:** tools and plans require verified owner+agent scope or explicit `full_activity` (local policy). Reasoning is never sent over durable Marmot.
- **Adapter:** the upstream adapter is unimplemented. Return and target inner IDs, never outer 445 IDs.

## 5. Current-state analysis (paths relative to `gnome/groundhog/`)

### 5.1 Durable DM receive
- **Subscription:** `GhDmInbox` subscribes to kind 1059 with `#p`=account on each kind-10050 inbox relay, with bounded backfill (`src/app/gh-dm-inbox.c:14,612–653,1084–1114`). `handle_wrap()` skips seen, rejected, pending and deferred wrap IDs (`:570–581`).
- **Unwrap:** `gh_nip17_unwrap_async` / `gh_nip17_unwrap_full_async(GhAccountController*, const gchar*, GhNip17UnwrapFlags, GCancellable*, GAsyncReadyCallback, gpointer)` / `gh_nip17_unwrap_finish` (`src/app/gh-nip17-inbox.h:95–127`; flags enum at `:103`). It does the following:
  - verifies the signed outer event (hard-coded kind 1059, `gh-nip17-inbox.c:188–233`) and recipient;
  - decrypts via the account signer and verifies the kind-13 seal;
  - decrypts again and requires an unsigned rumor;
  - verifies or computes the canonical rumor ID;
  - enforces rumor pubkey == seal signer (`:169–184,226–279,314–324,387–394,429–454`).
- **Kind allowlist:** 14/15/1068/1018 by default, with 7/5 and 444 opt-in (`:308–340,392–437`). **1201/1009 are rejected as `GH_NIP17_INBOX_ERROR_UNSUPPORTED_KIND`** (`:396–412`, error enum `gh-nip17-inbox.h:19–28`). `unwrap_done()` records final rejections that cost a signer call in `seen` namespace `GH_STORE_SEEN_REJECTED_WRAP` (= 5, `src/store/gh-store.h:301–312`; `gh-dm-inbox.c:531–552`). So **an upgrade that only changes the allowlist will miss previously rejected wraps** (§7.4).
- **Size bounds:** both the seal and the rumor plaintext are bounded by `GH_NIP17_MAX_PLAINTEXT` = 65535 (`gh-nip17-inbox.h:12`; `gh-nip17-inbox.c:263,383`).
- **Dedup and conversation key:** wrap and rumor IDs are kept in separate `seen` namespaces (`GH_STORE_SEEN_WRAP`=1, `GH_STORE_SEEN_RUMOR`=2; `src/app/gh-conversation-store.c:350–371`; `src/store/gh-store-conversations.c:299–347`). The conversation key is the sorted, unique, comma-joined roster of authenticated author + lowercase `p` recipients including the account (`src/app/gh-message.c:183–193`; `src/app/gh-outbox.c:1980–1997`). This already satisfies "scope to authenticated author + addressed roster". Never use a peer-supplied room ID.
- **Legacy seen-file import:** `gh-store-conversations.c:~1850–1904` imports only the `x` (rejected) lines of the legacy plaintext seen file into `GH_STORE_SEEN_REJECTED_WRAP`, then deletes the file. The one-time reset in §7.4 must run *after* this import.

### 5.2 Admission, store and model
- **Admission:** `GhConversationStore` classifies, invokes the account storage delegate, then updates the room model and emits signals. Hidden rows stop before insertion, and duplicates can merge relay provenance (`src/app/gh-conversation-store.c:342–472`). `GhAccountStore` (`src/app/gh-account-store.c`) owns store bind/unbind, checkpoint callbacks and the outbox lifetime. The inbox checkpoint lives in `gh-dm-inbox.c:91–116,234`.
- **Store:**
  - Per-account SQLCipher `store.db`, schema **v16** (`GH_STORE_SCHEMA_VERSION`, `src/store/gh-store.h:830`).
  - Migrations are numbered `migrations[]` SQL entries with a static count assertion, applied transactionally and logged to `schema_migrations` and `PRAGMA user_version`. Open refuses newer versions (`src/store/gh-store-schema.c:514–569`; `src/store/gh-store.c:1383–1414,1542–1548`).
  - There is no FTS index.
  - Messages persist `raw_json`.
  - MLS kinds 1200–1202 are excluded from unread and preview in SQL (`gh-store.c:2721,3213–3215,3260–3275,4268`) and in the model (`src/app/gh-conversation.c:368–372,524–543`).
- **Model:** `GhConversation` is `GListModel<GhMessage>` over a `GPtrArray`, ordered by `(created_at, rumor_id)` via `insertion_point()` binary search. It emits `items-changed` on insert (`gh-conversation.c:105–185,467–479,513–590`). Window positions and read logic use raw `(created_at, rumor_id)` and arrival sequence. In-place notify precedent: `gh_message_set_buzz_edit()` notifies `body`/`effective-body` (`gh-message.c:397–416`).

### 5.3 Size reality (correction to the profile's 65,536-byte target)
- NIP-44 v2 caps plaintext at 65,535 bytes, and Groundhog enforces that cap on both the seal and the rumor (§5.1).
- The seal carries the rumor as **padded** base64 NIP-44 ciphertext. `nip44_calc_padded_len` uses 8,192-byte chunks in the 32–64 KiB range (`nips/nip44/src/core/nip44_padding.c`). **A 65,536-byte rumor cannot be carried at all.** The largest rumor that fits depends on the signer:
  - **Local signer:** **40,960 bytes**. With a ~343-byte seal envelope, a 40,961-byte rumor pads to 49,152, which gives ~65.6 KB of base64, over the 65,535 cap.
  - **NIP-46 remote signer:** about **28,672 bytes**. Decrypts travel to the remote signer as a `nip44_decrypt` request that is itself NIP-44 plaintext (`src/identity/gh-nip46-session.c`), so the seal must stay under ~40,960 bytes.
- Therefore Groundhog's conformance requirement is to apply **no activity-specific size limit** below the existing NIP-44/NIP-59 transport bounds, and to accept every valid rumor those bounds can carry. That includes items far above the emitter's 8 KiB budget.
- Do not raise `GH_NIP17_MAX_PLAINTEXT` or change cryptographic formats.
- Report the discrepancy upstream to openclaw-nostr as a profile wording issue. It does not block Groundhog: both ceilings are far above the 8 KiB emitter budget.
- This replaces the context-builder draft's "transport-size release gate" (disable advertisement unless 65,536-byte nested round trips pass). Those round trips cannot pass under NIP-44 v2, so the gate would never open. Verification coverage stays: §11 tests the signer-specific boundary. The draft's per-layer bound check still applies to the signer RPC layer.

### 5.4 Outgoing DM
- `send_room_message()` builds a kind-14 rumor before enqueue and can rebuild it once with a disappearing-message expiration (`src/app/gh-outbox.c:2008–2023,2063–2110`).
- `gh_nip17_rumor_new_room_with_tags()` only adds emoji tags (`gh_emoji_tag_event()` → `nostr_nip30_add_emoji_full()`; `src/app/gh-emoji.c:15–41,80–119`). Internal `rumor_new_kind()` supports `extra` tag pairs, but the text constructor passes `NULL` (`src/app/gh-nip17-envelope.c:398–443,599–621`).
- The stored rumor and its ID are fixed at enqueue. The same `build->rumor_json` is sealed for every recipient and the self-copy (`gh-nip17-envelope.c:187–201,365–380`; `gh-outbox.c:1197–1201`).
- The outbox does not read GSettings. Settings are owned by `src/app/gh-app-services.c:282,2212`.
- `src/app/gh-dm-send.c` exists but contains no rumor constructor (grep for `rumor_new` finds nothing). It still needs a check that it doesn't bypass the outbox kind-14 path.

### 5.5 Relay lifecycle and existing 21059
- **`GhRelayScope`** (`src/relay/gh-relay-scope.h:185–215,225–240`):
  - Create with account generation, `NostrFilters` and a callback; add ≤16 URLs; configure per-URL AUTH (NONE/EPHEMERAL/ACCOUNT); start.
  - Owns signed-event verification, bounded event-ID dedup, per-URL EOSE (`:61–95`; `gh-relay-scope.c:576,847–869`), AUTH with authenticated REQ retry (an `auth-required:` CLOSED is held while AUTH runs, then the REQ is reissued once), and overflow recovery (`gh-relay-scope.h:12–54`).
  - The GNostr transport reconnects with 1–30 s exponential backoff (`src/relay/gh-relay-gnostr.c:185–284`). **Ordinary CLOSED does not reopen a subscription.** CLOSED details reach owners via `GhRelayUpdate.detail` (`gh-relay-scope.c:1064–1076`) as free text.
  - The scope does not generally enforce filter match, so the consumer must check kind and recipient. Update strings are callback-borrowed.
- **Live `limit:0` precedent:** Buzz presence/typing uses `nostr_filter_set_limit_zero(filter, TRUE)` with no `since`, and gates on authenticated EOSE (`src/buzz/gh-buzz-presence.c:390–459`; `libnostr/src/filter.c:769–785`).
- **Call signalling** (`src/app/gh-call-signalling.c:350–385,400–423`):
  - Subscribes to 21059 with `since=now−60s, limit=128` and `OWN_INBOX_READ` AUTH.
  - Validates the signed 21059 and decrypts an inner **signed call event** directly, not via `gh_nip17_unwrap`. It supports opt-in call tracing.
  - Surfaces CLOSED via `relay-status(notice,url,detail)`.
  - Neither its filter, its wire format nor its tracing is suitable for reasoning.

### 5.6 Existing Marmot activity
- **Precedent:** Alpha 6 (`docs/plans/groundhog-alpha6-2026-10-09.md:184–193`) introduced inline 1201 status rows, 1202 operation rows, hidden 1200 stream starts and ordinary kind-9 finals. Bead `nostrc-ji2j` (open) covers durable agent finals in White Noise groups.
- **Ingest** (`src/mls/gh-mls-service.c:2821–2865`):
  - `marmot_process_message()` runs inside a store transaction. The application author is verified against Marmot's authenticated sender, then a `GhMessage` goes to `gh_conversation_store_admit()`.
  - Malformed 1201/1202 are dropped without dropping the ratchet step.
  - The MLS storage delegate can commit a nested operation while the outer transaction is still open, so **new activity must not become visible until that outer commit succeeds**.
- **Constructor:** `gh_message_new_from_mls()` accepts 9, polls/votes and 1200–1202 — **not 1009** (`src/app/gh-message.c:1015–1081`). No code reads `turn`, and there is no revision logic.
- **Parser:** `GhAgentEvent {text, detail, type, icon_name}` (`src/app/gh-agent-event.h:8–18`). `gh_agent_event_parse()` handles 1201/1202 JSON objects ≤4096 bytes with `text`/`preview` (140 chars), `status`/`event_type` and `name` (64 chars). `compact_text()` strips control/format characters. `gh_agent_event_parse_message()` reads fallback `status`/`operation`/`operation-name` tags (`src/app/gh-agent-event.c:9–77,86–171`).
- **Row:** `GhAgentEventRow` (`src/ui/gh-agent-event-row.c:4–34,52–89`) is a C-built centered `GtkBox` with an icon and labels. It reparses on bind and has **no content subscription**.
- **Restore:** `gh_store_mls_attach()` → `restore_room()` pages non-hidden rows for 9, polls/votes and 1201/1202 and rebuilds them via `gh_message_new_from_mls(raw_json)` (`src/store/gh-store-mls.c:382–440,497–563`).

### 5.7 UI and attention
- **View and row:**
  - `GtkListView` + `GtkBuilderListItemFactory` + `GtkNoSelection` over `GhTimeline`, rendering `GhTimelineRow` (`data/ui/gh-conversation-view.blp:61`; `src/ui/gh-conversation-view.c:1928–1942`).
  - `GhTimelineItem` is declared in `src/ui/gh-conversation-view.h:25–45` (`get_message`, `get_is_agent`, `get_event_text`, run start/end, day label, reaction summary). `timeline_item_new()` flags agent kinds, and `GhTimeline` filters stream starts, malformed activity and votes (`gh-conversation-view.c:134–140,552–579`).
  - `gh_timeline_row_set_item()` routes to the chat or agent child (`src/ui/gh-timeline-row.c:23–45,61–86`).
  - Message bubbles observe in-place property changes (`src/ui/gh-message-row.c:2095–2103,2203–2217`).
  - There is no NIP-17/Marmot typing indicator. Buzz has one outside the rows (`src/ui/gh-buzz-ui.c:272–279`).
- **Notifier:** `on_message_added()` has no kind filter. Exclusion comes from `gh_conversation_is_unread()` in `room_prune()` (`src/app/gh-notifier.c:190–204,287–332,717–743`). Because activity in this design never enters `GhConversation`, it never reaches the notifier.
- **Settings:** `data/org.nostr.Groundhog.gschema.xml` (e.g. `link-previews`, `notifications-enabled`, `allow-calls-from-unaccepted`). Switch binding goes through the `switch_rows` table + `g_settings_bind(..., "active", G_SETTINGS_BIND_DEFAULT | G_SETTINGS_BIND_NO_SENSITIVITY)` (`src/ui/gh-preferences-dialog.c:270–292,2026–2040`). Static privacy checks live in `tests/check_privacy.py`.

## 6. Design: shared model and timeline

### 6.1 Activity items, not synthetic `GhMessage`s
Making each winning revision a new `GhMessage` would change row identity and cursor position. Updating a root `GhMessage` in place would mean separating its canonical rumor from its effective content, then auditing every message-policy, search, notification, reply and read-state consumer.

The sidecar costs one merge in `GhTimeline` and leaves chat semantics, pagination, unread and notifications intact. That is the more plausible alternative and the reason it is rejected. Legacy Marmot messages stay on their existing path; new-format events never get two display paths.

### 6.2 Components

| Component | Contract and ownership |
|---|---|
| `GhAgentActivityEvent` (immutable, app-local value) | Owns: canonical event ID and JSON; backend (NIP-17 or MLS); authenticated author; room key; kind; type; validated state, title, harness and item ID; turn; `gint64` version and wire `seq`; event time; optional root reference; typed fields and per-field cut counts; profile-specific linkage/expiry (`activity_request`, `live_until`, MLS epoch). Profile-specific constructors accept **already authenticated** data and return an owned event or a categorized validation error. Parsing is synchronous and GTK-free. Wire `seq` is never `GhMessage.seq`. |
| `GhAgentActivityItem` (final GObject) | One stable display object per scoped root ID, with immutable identity and a replaceable, immutable presentation snapshot. The snapshot holds display type (`turn`, `tool`, `plan`, generic Marmot), title, state, ordered display fields, provisional and outcome-unknown flags, and a presentation (ordering) key. Exposes a borrowed snapshot and read-only `notify::presentation`, signalled only on a semantic change. A change to the presentation key also repositions the item in the timeline. |
| `GhAgentActivityModel` (account-bound owner) | Owned by `GhConversationStore` and bound/unbound with the account store. Supplies a read-only per-room `GListModel<GhAgentActivityItem>` for a chat window. Invalidates affected root keys after a commit, expiry or visibility change. The conversation view retains only its current room's model. Durable queries run on the existing store owner context. The model never opens its own DB and never creates a room. |
| DM and Marmot reducers | Synchronous, GTK-free functions from one root chain plus backend context and `now` to an optional snapshot. No DB, clock, signer or GTK calls inside. They share decimal, tag, field and display-text helpers, but not admission or reduction policy. |

### 6.3 Timeline integration
- **Model and merge:**
  - `GhConversation` ordering and read cursors are unchanged.
  - Add an activity-item variant to `GhTimelineItem` (`src/ui/gh-conversation-view.h`). `GhTimeline` merges ordinary messages, activity items and its existing local timer row.
  - Recompute the merged projection when the window or an activity placement changes. Reuse `GhTimelineItem`s by identity and emit a splice only for the changed range. **Content-only changes must not splice the list.**
- **Activity items are not chat:** they break bubble runs and are not chat messages, unread anchors, scroll-to-new-message triggers, or reply/reaction targets.
- **Placement:**
  - Anchor each row at its **root's** chronological position, not the winning revision's timestamp.
  - Same-second `seq` ordering is local to its profile scope (DM turn; Marmot session). **Do not** introduce a comparator that compares `seq` sometimes and event ID otherwise; it can be non-transitive. Instead, partition same-second activity slots by sequence scope, sort each partition by `(root_seq, root_id)`, and put the entries back into their slots. Normal chat order is preserved.
  - Provisional rows (a 1009 before its root) use the earliest valid candidate's position. On root arrival the authoritative position replaces it, without changing item identity.
  - Query boundary seconds inclusively, then use raw chat cursors to decide window membership. A display comparison must never become a storage cursor.

### 6.4 Rendering (shared by DM and Marmot)
- **Binding:** `GhAgentEventRow` gains an activity-item binding alongside the legacy `set_message()`. Disconnect the prior item on rebind/dispose, clear labels and the accessibility summary on unbind, and notify `GhTimelineRow` when the summary changes.
- **Per type:**
  - **Turn:** an `AdwSpinner` + "Working…" while `running`. On `done`, an optional `duration_ms`. `cancelled` → "Stopped".
  - **Live vs historical (non-timer rule):** an unterminated turn (or tool) shows a spinner only if its latest snapshot was admitted **after the current DM inbox subscription's EOSE in this process**. Anything restored from the ledger or received in pre-EOSE backfill is historical and shows "Outcome unknown", not running. This reuses the catch-up/live boundary AGENTS.md requires; there are no timers.
  - **Tool:** an icon per `kind` and state as spinner/check/cross. Summary detail (command/path/query) in monospace, non-clickable, and collapsible (expander) when long. A subtle "shortened" mark appears when a peer `cut` is present.
  - **Plan:** a checklist card in wire order, updated in place within the same row. Plan `done` means every step in the snapshot is complete, not that the turn succeeded. A cleared plan (`state=cancelled`, empty entries) collapses to a single muted line showing the row's `content` fallback (e.g. "Plan cleared"). The next plan is a new row.
  - **Unknown Marmot types:** rendered generically. Never dump raw JSON.
- **Text and accessibility:**
  - Plain text only, with existing control/bidi sanitization (`compact_text()`), wrapping and localized status labels. No peer markup, no clickable/link-previewed paths or URLs, and no color-only status.
  - Large valid fields stay intact in the durable record. Only the displayed excerpt is bounded, and a peer-declared `cut` is distinguished from a local display truncation.
  - Running→terminal transitions update the accessible summary so screen readers announce them (GNOME HIG; use the `gnome-hig` skill when building the widgets).
- **Attention:** revisions replace rows in place with **no "edited" badge**. Activity never raises notifications, badges or unread counts.

## 7. Phase 1: durable DM rows and `summary` advertisement

### 7.1 Receive, validate and correlate
1. **Unwrap flag.** Add `GH_NIP17_UNWRAP_AGENT_DURABLE` to `GhNip17UnwrapFlags` (`gh-nip17-inbox.h:103`). Only the production DM inbox call site sets it. It admits 1201/1009 inside 1059 through the existing signed-wrap, recipient, seal, signer and canonical rumor-ID checks. Existing unwrap signatures, default flags and other callers are unchanged. Do not make these kinds sendable by broadening `gh-nip17-envelope.c`'s `dm_kind()`.
2. **Routing.** In `unwrap_done()`, route activity before generic `GhMessage` creation. The DM parser takes `const GhNip17Message *` and returns an owned `GhAgentActivityEvent *` or a categorized error. Derive the room key with the same roster normalization as `GhMessage`: factor that helper out of `gh-message.c:183–193`, don't write a second one. Scope is authenticated from the seal signer and the addressed roster, never from display tags. Self-copies (authored by the account) are valid only when the account is the author; clients don't normally author activity.

   **Store-generation tagging:** tag each in-flight durable unwrap with the account store generation. A completion whose generation no longer matches is dropped without admission or seen-recording; that happens on unbind, or on rebind of the same account to a new store generation. The live path uses the same rule.
3. **Validation (drop on failure):**
   - Exactly one each of `v, state, title, harness, item_id, seq, turn, fields, activity_request`, with profile arity and types.
   - Canonical decimal without overflow, sign, whitespace or leading zeros, up to `G_MAXINT64`. `v` and `seq` are positive. `activity_request` is exactly 64 lowercase hex.
   - A root has `v=1` and no `e`. A replacement has exactly one unmarked two-element `e` naming the root.
   - Enums are validated: item `state` (6 values), tool `kind` (8 values) and plan entry state (`pending|running|done`). **No per-type state matrix:** the profile defines none, and inventing one would drop valid emitter output (a correction to the context-builder draft).
   - `harness` must equal `openclaw`.
   - `cut` field names are limited to `text`, `plan`, `entries`, `command`, `path` and `query`; any other name rejects the event.
   - JSON `null` values in `body` reject the event, because the profile omits absent fields.
   - Forbidden or unknown tool body keys (`output`, `changes`, `input`, `cwd`, `exit_code`, error text, others) are **ignored and never rendered**. The event stays valid.
   - Each of these choices gets a mutation test (§11).
   - All text is UTF-8. `fields` parses to an object with a string `type` and an object `body`. At most one `cut` per field, with a valid decimal-string count.
   - `type=reasoning` on a 1059 carrier is invalid. Enforce the durable/live carrier distinction even if the 1059 wrap carries an expiration.
   - Do **not** use the legacy 4 KiB `gh_agent_event_parse()` or a body-only predicate for new events. Apply no size-only rejection within the transport bounds (§5.3).
4. **Grouping.**
   - Group activity by `(account, NIP17, roster, authenticated author, activity_request, turn)`. `turn` and `activity_request` are **reducer context** used for outcome-unknown and for keeping distinct turns separate.
   - **No join with chat records** (correction to the context-builder draft). Rows anchor at their root's chronological position (§6.3), words keep their normal chat position, and no grouped turn container is rendered (brief §7 is non-normative). A join would have no consumer and would need a new message-tag query.
   - The rule from the draft that still applies: never infer association from timing, display title or a bare `turn` token. A missing request or missing words never invalidate otherwise valid activity.
   - Reuse visibility classification: hide blocked or retained-hidden activity. Activity never accepts or creates a message request and never surfaces a room on its own.
5. **Commit semantics.**
   - Commit canonical activity and the accepted seen IDs together, then publish the affected chain to the model.
   - A duplicate wrap does nothing. A fresh wrap carrying an existing rumor records the wrap ID but adds no row.
   - A final malformed event follows the rejected-wrap path. A valid revision whose root is missing is **not** a rejection.
   - A store failure follows the inbox's deferred/checkpoint-hold path and leaves both displayed state and seen status unchanged.
   - Never fetch a missing root by ID from relays.
   - **Never log** inner JSON, content, `turn`, `item_id`, `activity_request` or event IDs.

### 7.2 Durable DM reducer
- **Candidates:** index by `(room, author, root_id)`, where `root_id` is the event ID for a root and the `e` target for a replacement. Each rumor ID contributes once. Before the root exists, choose a provisional display from internally consistent candidates. Don't merge identity fields or terminal state across incompatible candidate sets. Keep all candidates in storage for later reconciliation.
- **Root arrival:**
  - Keep only candidates whose author, roster, turn, request, kind/type and item_id agree with the root. Root identity, `seq` and placement are authoritative; mutable presentation comes from the winning eligible snapshot.
  - An inconsistent candidate never wins, even if it was shown provisionally.
  - If the root establishes a different turn grouping, move the existing item rather than leaving a second row.
- **Winner:**
  - Rank eligible candidates by `(v, created_at, rumor ID)`, all ascending; the greatest ranks highest.
  - **Tools (terminal no-regression):** if any eligible snapshot is terminal, the highest-ranked **terminal** snapshot wins outright, so its title, detail and duration are displayed. Otherwise the highest-ranked snapshot wins. Between two terminal snapshots, rank decides. This is a reduction of the available set, not an arrival-order rule.
  - **Other types:** the highest-ranked snapshot wins.
  - `seq` never decides a winner. Don't wait for missing versions or `seq` values.
- **Outcome unknown:**
  - A row with no terminal state has an unknown outcome, not success.
  - When the turn's `turn` item is terminal, still-nonterminal tools in that turn render "Outcome unknown", not spinning.
  - Never synthesize success or failure, infer completion from silence, or start a timeout that turns a running tool into a failed one. A late valid terminal snapshot replaces the unknown presentation.
- **Distinct turns:** a replayed request that reran the work gets a new `turn`. Both turns are shown; never fold them.
- **Never merge by `item_id`**, title or tool name.
- **Cost:** recompute only the affected chain and, when an authoritative turn boundary changes, that turn's dependent items. With indexed lookup, reduction is `O(k log k)` time and `O(k)` memory for a chain of `k` receipts. All candidates are retained, because a provisional winner can become ineligible when its root arrives.
- **Idempotence:** replaying the same wrap, or the same rumor via another relay, changes nothing.

### 7.3 SQLCipher v17 ledger
Append migration v17 and set `GH_STORE_SCHEMA_VERSION` to 17; do not modify v1–v16. One table serves as the durable ledger. Its nullable backend-specific columns mean Phase 3 needs no second migration.

| `agent_activity_events` column | Shape |
|---|---|
| `backend`, `room_key`, `event_id` | `INTEGER NOT NULL` (existing NIP-17/MLS backend values only); `TEXT NOT NULL` backend key (normalized roster or raw group hex); `TEXT NOT NULL` canonical event ID. Composite **primary key** over all three. The account is implicit (per-account DB). |
| `root_id`, `author`, `turn_id`, `item_id`, `item_type` | `TEXT NOT NULL`. `root_id = event_id` on roots. Values come from validated canonical data. |
| `request_id` | Nullable `TEXT`, default `NULL`. Required by the DM parser, absent for Marmot. |
| `version`, `wire_seq`, `created_at` | `INTEGER NOT NULL`. Version positive, wire seq nonnegative, timestamp positive. |
| `expires_at`, `mls_epoch` | Nullable `INTEGER`, default `NULL` (no expiry / no MLS epoch). Preserves authenticated expiry/epoch where applicable. **Never stores the live TTL.** |
| `raw_json`, `received_at` | `TEXT NOT NULL` canonical authenticated event JSON; `INTEGER NOT NULL` local receipt time for the existing retention policy. |

- **Indexes:** `(backend, room_key, author, root_id)` for complete chains; `(backend, room_key, created_at, event_id)` for window discovery; `(backend, room_key, author, request_id, turn_id)` for turn invalidation; and a partial expiry index on non-null `expires_at`.
- **No conversation foreign key:** use a room key, because activity can arrive before the first chat message.
- **Cleanup:** explicitly delete sidecar rows on DM room forget, MLS group removal and account retention/purge, keeping the existing replay/forget semantics. SQL, export and diagnostics surfaces must never return activity as ordinary messages.
- **Store API** (new `src/store/gh-store-agent-activity.{c,h}`):
  - Synchronous `gboolean gh_store_agent_activity_admit(GhStore *store, const GhAgentActivityEvent *event, const gchar *wrap_id, GhStoreDisposition disposition, GhStoreAgentActivityResult *out_result, GError **error)`. On success it returns `NEW`, `DUPLICATE` or `HIDDEN`; on storage failure it returns `FALSE` with `GError`. It also exposes owned chain and window query results.
  - Uses existing transaction and seen primitives, not a second accepted-wrap registry.
  - Policy is applied before writing: drop per account policy; retain-hidden only where existing policy permits retention, excluding it at projection. Policy is re-evaluated on reload and visibility-epoch changes, and nothing is visible during an epoch whose policy is unresolved.
  - In explicit "continue without saving" mode it binds a memory DB, never a plaintext side file. If no store is bound, durable admission is deferred.

### 7.4 Previously rejected wraps (decision: no recovery)
- **The problem:** pre-v17 builds record 1201/1009 wraps in `GH_STORE_SEEN_REJECTED_WRAP` with no kind provenance, so those wraps stay skipped.
- **Decision:** from v17 on, 1201/1009 are never recorded as `UNSUPPORTED_KIND` rejections; they are accepted or dropped as invalid activity. Wraps already rejected stay rejected.
- **Why no recovery:**
  - Before the upgrade, Groundhog never advertised. Only wraps an operator force-sent with `rich` could have been rejected, and only those still within the bounded backfill window are recoverable.
  - The brief accepts partial history ("render whatever you have").
  - The context-builder draft's recovery needed a marker table (`agent_activity_upgrade`), ordering after the legacy `x` seen-file import (`gh-store-conversations.c:~1850–1904`), a DM checkpoint rewind and re-decryption of every rejected wrap in the window, which means NIP-46 round trips for remote-signer accounts. That cost outweighs a marginal benefit.
- **If the owner later wants recovery,** use the draft's design: clear only the rejected namespace once, after the legacy import; rewind to the bounded backfill floor; commit a singleton completion marker atomically; cap the signer load. Never clear all seen IDs, use an unbounded REQ, or clear on every launch.

### 7.5 Startup and window replay
- **Order:** on store bind, make the ledger available before the inbox starts pumping.
- **Window discovery:**
  - When a room becomes visible or its window changes, discover roots and provisional chains whose anchors fall in the window, then fetch **all** eligible revisions for those chains regardless of chat page boundaries.
  - An orphan uses its provisional anchor. Once a real root exists, discovery follows the root, not a recent revision.
  - Load a complete same-second boundary for ordering.
- **Replay:** use current policy and clock, reparse canonical data and skip invalid stored rows with a redacted count. Then apply the same reducer as live admission.
- **Failure and lifecycle:**
  - If a query fails, keep the last committed projection for an unchanged window. On room or account change, clear it and retry through ordinary reload; never show a projection from the prior room.
  - Clear model references and pending invalidations on unbind, including same-account reopens.
  - Retention and expiry invalidate loaded chains as well as DB rows. A retained orphan replacement must not revive a locally purged root; use the existing durable root seen evidence (`GH_STORE_SEEN_RUMOR`) to tell known-purged DM roots from never-seen roots.

### 7.6 Preference and send path
- **Preference:**
  - New app-global boolean GSettings key `private-agent-activity`, default `false`, under Privacy → Conversations in Preferences. Label: **Request agent activity**. Subtitle: it asks recipients of encrypted NIP-17 text messages to send activity updates, and live reasoning, when available, is never saved.
  - Builds that cannot honor it gate the row via `gate_row()`. Add the key to `tests/check_privacy.py`'s allowlist.
  - The key gates advertisement and the Phase-2 live subscription. It does not hide already stored history or stop validation of unsolicited durable activity, which the operator can force regardless.
- **Mode:**
  - App-local enum `GhAgentActivityMode { NONE, SUMMARY, SUMMARY_LIVE }`. Add a synchronous, generation-qualified mode setter to `GhOutbox`.
  - `GhAppServices` owns the settings signal and applies the current mode to each newly bound outbox before it can enqueue. An old generation or no eligible account means `NONE`. Phase 1 selects at most `SUMMARY`.
- **Construction:**
  - Add a mode-aware kind-14 constructor in `gh-nip17-envelope.{c,h}`: the existing `gh_nip17_rumor_new_room_with_tags()` arguments plus the mode. The old entry point delegates with `NONE`.
  - Reuse recipient, emoji and expiration handling, and compute the canonical ID after the final tag set.
  - Encode **exactly one** `["agent_activity","1","summary"]` or `["agent_activity","1","summary+live"]`; `NONE` emits no tag. (Correction: the context-builder draft omitted the `"1"` version element. The brief and profile require the three-string form.)
- **Where the mode applies:**
  - Snapshot the mode once in `send_room_message()` and pass it to both constructions, including the disappearing-message rebuild.
  - Retries and self-copies use the unchanged stored bytes. An already-queued `summary+live` tag is immutable, so readiness changes affect only newly enqueued rumors.
  - No tag on files (kind 15), polls, votes, reactions, deletions, welcomes, seals or outer wraps.
  - Audit all production kind-14 entry points, including `gh-dm-send.c`. Any production path that bypasses the outbox goes through the same mode injection. Standalone envelope and test helpers stay default-off and preference-unaware.

## 8. Phase 2: live DM reasoning and readiness

### 8.1 Separate subscription (decision)
Add `GhAgentLiveInbox` (new `src/app/gh-agent-live-inbox.{c,h}`). Reasons to keep it apart from call signalling:
- A REQ shared with call signalling would either violate `limit:0` or change call behavior (`since=now−60s, limit=128`).
- It would also mix unrelated decrypt and trace lifetimes; call tracing must never see reasoning.

`gh-call-signalling.c` and `gh-relay-scope.{c,h}` need no changes.

`GhAgentLiveInbox` is an app-owned main-context GObject:
- It exposes a read-only `healthy` property and a room-scoped, memory-only presentation feed.
- It owns one scope **per eligible own-inbox URL**, plus bounded receive state, expiry sources and cancellation.
- It uses the current account's validated kind-10050 relay list, deny and address-provenance rules, network-session transport, and `GH_AUTH_PURPOSE_OWN_INBOX_READ`. There is no discovery and no public fallback.
- The filter is exactly kind 21059, `#p`=account, explicit `limit:0` (`nostr_filter_set_limit_zero`), no `since`, no paging.

### 8.2 Readiness state machine (per URL)

| Transition | Effect |
|---|---|
| Signer backend | Live readiness requires a **local signer** (default; §14). NIP-46 accounts never become live-ready and advertise `summary`. Each snapshot needs two decrypts, and over NIP-46 those are relay round trips that may need approval. With a 15 s TTL and one operation chain in flight, snapshots would expire or saturate the queue and could trigger repeated approval prompts. |
| Start, reconnect, or authenticated REQ retry | Not ready until the current REQ's EOSE; never decrypt pre-EOSE events. A clean EOSE without AUTH on an open relay is accepted. When AUTH was required, the post-AUTH authenticated EOSE is required. An AUTH challenge alone doesn't prove that authentication was required or refused. |
| Eligible EOSE | URL becomes ready. Advertise `summary+live` when ≥1 URL is ready, the signer can service unwraps, the same account is current and the preference is on. EOSE shows an active subscription, not that the relay forwards every event. |
| `CLOSED` (including `auth_retry_pending`), error, disconnect or `AUTH_REFUSED` | URL is immediately not ready. **Never classify support or refusal from CLOSED free text.** Any CLOSED downgrades, which satisfies "if a relay refuses 21059, fall back to `summary`". A pending AUTH or overflow retry may recover through `GhRelayScope`; only a fresh eligible EOSE restores readiness. The transport handles reconnect; never spin up replacement REQs on ordinary CLOSED. NIP-11 may inform diagnostics but is not a readiness signal. |
| Scope rebuild, network/relay-policy change, setting off, signer loss, account switch or stop | Invalidate the receive epoch before cancelling. Clear live text and outstanding work, and recalculate the mode synchronously on the owner context. Setting off → `NONE`. Otherwise, losing live availability → `SUMMARY` if durable advertisement is still eligible. |

### 8.3 Receive pipeline
- **Copying and dedup:** one scope per URL means a pre-EOSE copy on one URL can't suppress a post-EOSE copy on another through scope-wide dedup. Copy callback data only after carrier/recipient checks and readiness, and also check the `stored`/`backfill` flags.
- **Queue:** a bounded account-level queue of 64 waiting wraps with one signer operation chain in flight. Dedup by wrap and rumor across ready URLs, scoped to the live epoch. On saturation, drop new arrivals with no persistence, retry or checkpoint change.
- **Epochs:** tag jobs with account generation, scope instance and receive epoch, and drop completions that no longer match.
- **Losing URLs:** when a URL is lost, clear the reasoning attributable to it and cancel its queued or in-flight work. When the last ready URL is lost, clear all reasoning. Never resurrect a cleared snapshot from another already-seen copy.
- **Unwrap entry point:** add an explicit live unwrap in `gh-nip17-inbox.{c,h}` with the same async/cancellable shape and a distinct carrier policy. It shares the existing seal/rumor validation stages, not the call parser.
  - The layer structure is settled by profile §2: 21059 → kind-13 seal → 1201/1009 rumor, recipient-only.
  - The concrete change is to parameterize the outer kind that `parse_signed(wrap_json, 1059, …)` hard-codes (`gh-nip17-inbox.c:226`).
  - The live entry point accepts **only** 21059 + `type=reasoning`, and **rejects rumors authored by the account** (there is no live self copy).
  - The durable entry point never accepts reasoning, and turn/tool/plan on 21059 are ignored.
- **Validation:** authenticate author and roster before reduction. Require a singleton canonical `live_until` on every snapshot, including the empty `done`. Drop already-expired input before projection. No arrival is ever persisted.

### 8.4 Live state and TTL
- **Keying (correction to the context-builder draft):** profile §2 gives reasoning one root per segment, and a turn can have several segments. So snapshots and watermarks are keyed by **`(room, author, root_id)`**, not by turn. A turn key would let segment 1's `v=3` beat segment 2's `v=1` root, and segment 1's `done` would suppress segment 2.
- **Snapshots:**
  - Keep one current full snapshot per root key, plus a minimal ordering/end watermark, in memory only.
  - A newer snapshot by the §7.2 rank rule replaces the old one (never appends); duplicates and lower-ranked snapshots are no-ops.
  - A live 1009 whose root never arrived (pre-EOSE, queue saturation, URL not ready) **is shown provisionally** under its `e` root key, because a full replacement is self-contained.
  - `done` removes the visible snapshot immediately and keeps a text-free watermark for the stream's valid lifetime, so a lower-ranked snapshot can't revive it.
  - If capacity fills, drop additional streams rather than evicting still-valid `done` watermarks.
- **TTL:**
  - Accept until `min(live_until, receipt_time + 15 s)`.
  - Use one next-deadline main-context source for the earliest live deadline, and recheck wall time on dispatch and before rendering, so a late timer or resume never shows expired text.
  - This is a deadline, not polling: there are no periodic ticks.
- **UI ownership and placement:**
  - `GhAgentLiveInbox` is owned by `GhAppServices` and is account-bound.
  - `GhConversationView` obtains a per-room feed through `gh_agent_live_inbox_get_room_feed(GhAgentLiveInbox *, const gchar *room_key)`, a `GListModel` of transient live items, and hands it to `GhTimeline` for merging. The view drops it on room change.
  - **Slot rule:** a live item sorts within its turn by root `seq` (the profile shares `seq` across carriers within a turn), after the turn's anchor. If the turn's durable rows are absent, it goes at the end of the timeline.
  - A closed view releases widget text. Opening a view shows only still-valid snapshots for its current room.
  - The row is a transient collapsible "Thinking…" row and creates no chat or ledger entry.
- **Never persist reasoning:**
  - No raw or derived reasoning in the DB/WAL, files, tracing, diagnostics, notifications, clipboard actions or error strings.
  - Release queued and displayed copies promptly on cancellation or expiry, and zero buffers where practical.

## 9. Phase 3: Marmot vocabulary upgrade (separate reducer)

- **Legacy bodies:**
  - Keep genuine legacy 1201/1202 `text`/`preview` bodies and fallback tags on receive and restore. A Marmot classifier tells legacy from new format by the profile's new-format discriminants (presence of `fields`/`v`/`item_id`).
  - Once an event claims the new format, invalid fields never fall back to legacy.
  - 1200 stays hidden.
  - 1202 controls are **display only**: no actions, command execution, approvals or remote state.
  - No live reasoning over Marmot.
- **Routing:**
  - After `marmot_process_message()` and sender equality (`gh-mls-service.c:2821–2865`), route new-vocabulary 1201/1009 to their own parser and ledger admission. Don't broaden the generic MLS page queries to show revisions.
  - If `gh_message_new_from_mls()` stays the common authenticated-event constructor at service entry, allow 1009 there explicitly and route it **before** `gh_conversation_store_admit()`. The legacy `gh_agent_event_is_kind()` semantics stay intact; 1009 is not added globally.
- **Transactions:**
  - Invalid application payloads still let the authenticated ratchet step commit. A storage failure rolls back the ratchet step and the activity together.
  - Defer invalidation and publication until the **outermost MLS commit succeeds**, and never attach UI work to the nested store commit.
- **Scope and association:**
  - Scope chains to `(account, MLS group, authenticated author, root_id)`. `turn` is reducer context only, the same as for DM (§7.1.4): there is no join with kind-9 words.
  - Kind 9, including `turn`/`phase=commentary` words, stays ordinary for preview, unread, attachments and notifications. Groundhog doesn't parse those tags.
  - No DM `p`, `activity_request`, capability tag or `live_until` requirements.
- **Reducer rules:**
  - Winner by `v → created_at → ID`. Same-second roots are ordered by **session** `seq`.
  - Roots and versions expire independently: an expired version can't win, and an unexpired edit can't resurrect an expired root.
  - Never project an edit alone as a replacement for an unavailable root.
  - A valid new root can continue version numbering independently.
  - No DM terminal-tool monotonicity.
  - Unknown types display generically after the common structure validates.
- **Epochs and withdrawal:**
  - At store replay and after MLS epoch or conflict changes, apply the existing group visibility/withdrawal evidence to activity.
  - Persist the source epoch (`mls_epoch`) and invalidate affected chains in the same commit that changes group visibility. An unavailable, expired or withdrawn root can't present its replacements.
  - v16 legacy rows stay on the legacy path; no guessed root/session metadata is backfilled.
  - Confirm in the full MLS service whether conflict resolution and epoch purge enumerate message rows or target IDs, then attach sidecar cleanup and invalidation at those same transaction boundaries.
- **Policy:** the profile's tool/plan visibility policy (verified owner+agent chat or `full_activity`) is local policy. Apply it as a display filter if Groundhog has an equivalent signal; otherwise render all valid rows and record the gap in the bead. Groundhog sends nothing, so it is not an emitter.

## 10. File-by-file impact

The table names the production owners. Paths not yet read in full are confirmation points, not claims about function signatures.

| Files | Changes |
|---|---|
| `src/app/gh-agent-event.{c,h}` | Keep legacy APIs. Reuse `compact_text()` sanitization for the new snapshot formatter. No global redefinition of legacy visibility. |
| **New** `src/app/gh-agent-activity.{c,h}`, `gh-agent-activity-dm.{c,h}`, `gh-agent-activity-marmot.{c,h}` | Shared owned event and presentation types, and distinct profile parsers/reducers. DM lands first. Marmot depends on the shared types and storage, not on DM reduction. |
| **New** `src/app/gh-agent-activity-model.{c,h}`; `src/app/gh-conversation-store.{c,h}` | Account/room model ownership, synchronous query binding, and replace/clear/invalidate hooks. Existing message admission signatures and signals are unchanged. |
| `src/app/gh-nip17-inbox.{c,h}`, `gh-dm-inbox.{c,h}` | Durable opt-in flag, routing of verified activity, and an account-store-bound admission callback if the inbox needs one. Phase 2 adds the dedicated live unwrap. The 1059 subscription and default unwrap behavior are unchanged. |
| `src/app/gh-message.{c,h}` | Factor out authenticated roster normalization. Phase 3 allows 1009 only where the service routing needs it. No synthetic activity messages and no read-order changes in `gh-conversation.c`. |
| `src/store/gh-store-schema.c`, `gh-store.h`; **new** `gh-store-agent-activity.{c,h}` | v17 migration, indexes, upgrade marker, and transaction-safe ledger APIs and queries. |
| `src/store/gh-store-conversations.{c,h}`, `gh-store.c`; `src/app/gh-account-store.c` | Activity lifecycle: bind/unbind with store-generation tagging, retention, room forget, same-account reopen. Uses the existing purge and account-forget paths. No seen/checkpoint reset (§7.4). No keychain or credential changes. |
| `src/app/gh-app-services.c`, `gh-outbox.{c,h}`, `gh-nip17-envelope.{c,h}`, (audit) `gh-dm-send.c` | Settings-to-mode binding, new-outbox initialization, and the kind-14-only mode-aware constructor. |
| **New** `src/app/gh-agent-live-inbox.{c,h}` | Phase-2 service. Reuses `GhRelayScope` and the existing AUTH/deny policy APIs. |
| **New** `src/app/gh-timeline-merge.{c,h}` (GTK-free) | The placement and merge algorithm: same-second partitioning by sequence scope, provisional anchors, re-anchoring on root arrival, live-item slots, and identity-preserving splice computation. It is factored out of `GhTimeline` so it can be unit-tested **headless**. |
| `src/ui/gh-conversation-view.{c,h}`, `gh-timeline-row.c`, `gh-agent-event-row.{c,h}` | `GhTimeline` calls `gh-timeline-merge`. Also activity binding, notify hookups and accessibility. Phase 2 adds the live row variant. `GhTimelineItem` is declared in `gh-conversation-view.h:25`. |
| `data/org.nostr.Groundhog.gschema.xml`, `src/ui/gh-preferences-dialog.c`, its Preferences `.blp`, `tests/check_privacy.py` | Default-off key, switch row and build gating, and the privacy allowlist entry. Confirm the exact Preferences resource path in the build source list. |
| `src/mls/gh-mls-service.c`, `src/store/gh-store-mls.{c,h}` | Phase-3 ingestion, post-outer-commit invalidation, group-specific ledger lifecycle and conflict visibility. Existing message page/restore stays for legacy rows. |
| `CMakeLists.txt`, `TestInventory.cmake`, repo `tests/selection/inventory.json` | Wire the GTK-free app and store sources without introducing a static-library dependency cycle. Keep live under the inbox/account targets and Marmot under the MLS gates. Register the tests in §11. |
| `CMakeLists.txt:2–11`, `VERSION_MANIFEST.md:420`, `flake.nix`, `packaging/archlinux/groundhog/PKGBUILD`, `packaging/rpm/groundhog.spec`, `packaging/debian-desktop/changelog`, `data/org.nostr.Groundhog.metainfo.xml` | One Groundhog **MINOR** bump, `0.14.0` → `0.15.0` (first prerelease `0.15.0-alpha1`), landing **with items 1–3**. Those items ship the schema v17 storage-format change and render operator-forced activity, so they are user-visible (AGENTS.md: the version update lands with the change). Synchronize every listed copy together and verify against the manifest. Latest-release and release-tag columns stay untouched until publication. No shared-library version change, because the design is app-local. |
| **New** `tests/app/fixtures/agent-activity/dm-wire.json`, `marmot/` (with `marmot/LICENSE`) + `PROVENANCE` note | Vendored MIT fixtures pinned to an openclaw-nostr commit and to the Marmot pin `2f213a4…`. Original vectors are immutable. |

## 11. Verification

| Area | Test (CTest name) | Cases |
|---|---|---|
| Fixture parser + DM reducer | `tests/app/test_agent_activity_dm.c` (`groundhog-agent-activity-dm`) | **Fixture vectors:** all **9 durable** vectors parse and reduce to hand-written expected states (tool revision replaces root; terminal turn; plan card). **Validation mutations:** duplicate and missing tags; `v`/`seq` overflow, sign, leading zero and whitespace; non-hex or uppercase `activity_request`; 1201 with `e`; 1009 with 0 or 2 `e`, or a marked `e`; reasoning on 1059; unknown type; bad `fields` shape; bad or duplicate `cut`; unknown `cut` field name; `harness ≠ openclaw`; `null` in `body`; forbidden tool keys ignored, not rendered, event still valid; a valid non-matrix type/state pair accepted. **Fold:** a terminal tool snapshot beats a higher-ranked nonterminal one, and its detail is displayed. **Scoping:** wrong recipient or sender, and cross-roster/request collisions. **Reducer:** mismatched roots; tool regression after terminal; `v` ties broken by `created_at` then ID; 1009 before root (provisional, then authoritative); an inconsistent provisional winner that is later discarded; every arrival permutation; never merging by `item_id`; outcome-unknown after a terminal turn; distinct turns not folded; idempotent replay. |
| Unwrap round trip | same test file, or extend `tests/app/test_account_controller.c:2205–2211` | Re-wrap fixture rumors with disposable keys into genuine signed 1059 wraps. For encrypted variants, recompute canonical IDs and repair references only in the disposable copies. Same rumor in distinct wraps (dedup by rumor). A 40,960-byte rumor is accepted on the local-signer path, and a ~28,672-byte one on the NIP-46 path (§5.3). **Over-cap:** a hand-built over-cap seal is rejected by the inbox's `bounded()` check, and the sender-side builder refuses an over-cap rumor; a genuine wrap is impossible because `nip44_encrypt` refuses it. A completion from a stale store generation is dropped. A 1201/1009 is never recorded as a rejected wrap. Durable spinner shows only for post-EOSE admissions. |
| Timeline merge (headless) | `tests/app/test_timeline_merge.c` (`groundhog-timeline-merge`) | Same-second partitioning by sequence scope (no non-transitive comparator); provisional anchor replaced on root arrival with stable identity; content-only change emits no splice; live-item slot within its turn and the end-of-timeline fallback; window boundary seconds. |
| Legacy parser | extend `tests/app/test_agent_events.c` | Legacy 1201/1202 still parse; new-format events never fall back to legacy. |
| Store | `tests/store/test_store_agent_activity.c` (`groundhog-store-agent-activity`) | v16 → v17 migration and idempotent reopen (pattern: `tests/store/test_store.c:1649–1672`). Rollback on failed admission. Policy and retention. Room forget and account purge delete sidecar rows. Restart reconstruction. Root and winner on different chat pages. Purged root not revived by an orphan. The ledger never contains `live_until`/reasoning. |
| Outbox / advertisement | extend the existing production outbox tests | Off/on; exactly one three-element tag; recipient copies carry it, and seal and outer tags do not; self-copy; room fan-out; emoji coexistence; disappearing-message rebuild; unchanged retries; no tag on kinds 15/1068/1018/7/5. |
| Live | `tests/app/test_agent_activity_live.c` (`groundhog-agent-activity-live`) | Uses the existing transport seam and a **fake clock, no sleeps**. Both live vectors. Mutations: wrong carrier; turn/tool/plan on 21059; self-authored live rumor; pre-EOSE delivery; missing, duplicate or expired `live_until`; malformed `done`. **Multi-segment:** segment 2's root (`v=1`) shows after segment 1 reached `v=3`, and segment 1's `done` doesn't suppress segment 2. A provisional live 1009 without its root is shown. A NIP-46 account never advertises `summary+live`. Drives public EOSE, AUTH retry and refusal, `CLOSED`, overflow recovery, disconnect, account switch and delayed signer completion. Checks `summary+live → summary → summary+live`, preference-off `NONE`, the `min(live_until, receipt+15s)` TTL, unchanged call-signalling subscription behavior, and no reasoning bytes in the DB, WAL, logs or notifications. |
| Marmot | `tests/mls/test_mls_agent_activity.c` (`groundhog-mls-agent-activity`), or the existing MLS-service target if it already owns the transaction harness | Vendored pinned Marmot examples pass the codec; 1009 accepted; session ordering; independent root/version expiry; a new root continuing versions; generic unknown types; kind-9 commentary stays ordinary; legacy restart; 1202 inert; no reasoning. Injected outer-transaction failure and group conflict/withdrawal render no rolled-back or withdrawn activity. |
| UI | extend the conversation-view UI test (binding and accessibility; merge logic is covered headless above) | Stable row identity across revisions; cleared-plan collapsed line; plan updates in place; accessible summary updates; recycled-binding cleanup; no unread, badge or notification side effects; no "edited" badge. Uses the display-required/exit-77 convention (`tests/ui/test_call_ui.c:844–865`); **a skip is not UI verification.** |

**Commands:**
- Register the new tests in `CMakeLists.txt`, `TestInventory.cmake` and `tests/selection/inventory.json`.
- `scripts/test-gate.sh --base "$BASE" --head "$HEAD_SHA" --explain` to inspect selection, then run it without `--explain`. Include the account/store, outbox, relay/AUTH, call-signalling regression, Preferences/privacy (`tests/check_privacy.py`), MLS and packaging tests as their paths become affected.
- `ctest --test-dir <build> -R '^groundhog-(agent-activity|store-agent-activity|mls-agent-activity|timeline-merge)'` for focused runs.
- Run the `nostr-protocol-smells` skill (or the `nostr-protocol-review` workflow) before merging each phase. AGENTS.md requires it for relay/protocol changes.

**Manual OpenClaw acceptance** (a separate bead with a named owner, per AGENTS.md):
- **Setup:** disposable accounts and controlled own-inbox relays (`wss://nos.lol` or a private relay — never relay.damus.io). OpenClaw ≥ 2026.9.1 with the emitter enabled.
- **Advertisement:** verify the off-state DM has no tag; `summary` on a durable-only path; `summary+live` after EOSE; downgrade on refusal or disconnect; restoration on a fresh EOSE.
- **Rendering:** turn/tool/plan update in place, and the Thinking… row clears on `done` or TTL. Ordinary chat attention indicators are unchanged.
- **Restart:** durable reconstruction works and no reasoning remains.
- **Record** relay and signer versions and the actual outcomes.

## 12. Implementation order and execution index

| # | Work item | Goal | Done when | Key files | Depends on | Size |
|---|---|---|---|---|---|---|
| 0 | Pin inputs | Vendor fixtures and confirm owners | `dm-wire.json` and the Marmot examples (+ LICENSE) vendored with provenance; transaction/checkpoint/MLS owners confirmed; upstream size-discrepancy issue filed with openclaw-nostr | `tests/app/fixtures/agent-activity/` | — | S |
| 1 | Shared types + DM parser/reducer | GTK-free event, item and DM reducer | `groundhog-agent-activity-dm` passes all fixture and mutation cases | `src/app/gh-agent-activity*.{c,h}` | 0 | L |
| 2 | v17 ledger | Durable persistence and replay | `groundhog-store-agent-activity` passes migration, lifecycle and restart | `src/store/gh-store-schema.c`, `gh-store-agent-activity.{c,h}`, `gh-account-store.c` | 1 | L |
| 3 | Inbox routing + model + timeline merge + version bump | Durable rows visible in the real UI | Unwrap round trip and `groundhog-timeline-merge` pass; UI test shows stable in-place rows with no attention effects; version 0.15.0 synchronized across all manifest sources. Items 1–3 land **together** (schema, routing, replay and version are atomic) | `gh-nip17-inbox.*`, `gh-dm-inbox.*`, `gh-agent-activity-model.*`, `gh-timeline-merge.*`, `gh-conversation-view.*`, `gh-timeline-row.c`, `gh-agent-event-row.*`, version files | 1, 2 | L |
| 4 | Preference + `summary` advertisement | Opt-in advertising | Outbox tests pass (byte-equal tag vs fixture requests); privacy check passes | gschema, preferences dialog, `gh-app-services.c`, `gh-outbox.*`, `gh-nip17-envelope.*` | 3 | M |
| 5 | Live inbox + reasoning UI + `summary+live` | Memory-only reasoning | `groundhog-agent-activity-live` passes; persistence audit shows zero reasoning bytes. Subscription, UI and mode upgrade land together | `gh-agent-live-inbox.*`, `gh-nip17-inbox.*`, row/view | 4 | L |
| 6 | Marmot upgrade | Turn/tool/plan on MLS | `groundhog-mls-agent-activity` passes, including transaction-failure and withdrawal cases | `gh-mls-service.c`, `gh-store-mls.*`, `gh-agent-activity-marmot.*`, `gh-message.*` | 2, 3 (independent of 5) | L |
| 7 | Protocol review + test gate | Pre-merge verification | `nostr-protocol-smells` findings resolved; `scripts/test-gate.sh` affected run green | — | each phase | S |
| 8 | Manual OpenClaw acceptance (separate bead) | Interop | Checklist in §11 recorded | — | 4, 5 (6 for Marmot) | M |

**Why this order:** durable DM is the core of the brief and is a prerequisite for any advertisement. Advertising before the client can render would cause the agent to send rich activity that Groundhog drops. Live reasoning depends on the advertisement mode plumbing. Marmot reuses the shared types, ledger and widgets but not the DM reducer, so it can run in parallel with Phase 2 once item 3 lands.

## 13. Risks and migration notes
- **Rollback:** v16 binaries refuse a v17 store (`NEWER_SCHEMA`). Never auto-downgrade, delete or recreate storage. Downgrading needs a pre-upgrade store backup, and restoring it discards later changes. Release notes must say so.
- **Unrecoverable history:** 1201/1009 wraps rejected by pre-upgrade builds stay hidden (§7.4). Late devices may see none, some or all of a turn's rows; render whatever is present.
- **Privacy:** the ledger adds sensitive history to encrypted storage. Verify room/account forget, retention, hidden history and MLS conflict handling against both SQLite contents and visible projections. The live path must have no ledger or logging dependency.
- **Conformance dependencies:**
  - The live-layer structure is settled (§8.3). The Marmot session/expiry rules must be confirmed against the pinned Marmot document and vendored examples before Phase 3 is wired.
  - A mismatch must be reported as such, never hidden by narrowing validation or changing the wire format.
  - The 65,536-byte wording is an upstream discrepancy (§5.3), not a Groundhog blocker.

## 14. Open questions (material only)
The planning defaults in §2 are applied throughout. Changing any of them alters the design as follows:
1. **`summary+live` for NIP-46 accounts?** Default: no. Enabling it requires a concrete readiness signal for remote-signer decrypt capacity and approval behavior, plus matching Phase-2 tests.
2. **Recover pre-upgrade rejected wraps?** Default: no (§7.4). Enabling it restores the draft's marker table and checkpoint rewind in item 2.
3. **Show a live 21059 revision without its root?** Default: yes (§8.4).
4. **Strict `harness == openclaw`?** Default: strict, per profile v1. Relaxing it would accept any nonempty value for forward compatibility.
5. **Marmot `full_activity` / owner+agent signal:** does Groundhog have an equivalent local signal to filter tool and plan rows (§9)? If not, Phase 3 renders all valid rows and records the gap.

## 15. References
- Client brief, frozen profile, fixtures and emitter plan: see §1.
- Marmot Agents in Chats v1 (pinned): https://github.com/marmot-protocol/marmot/blob/2f213a42850c67d60b731e7b6a6c2161bdc13956/features/agents-in-chats.md
- NIP-17 https://github.com/nostr-protocol/nips/blob/master/17.md · NIP-44 https://github.com/nostr-protocol/nips/blob/master/44.md · NIP-59 https://github.com/nostr-protocol/nips/blob/master/59.md · NIP-40 https://github.com/nostr-protocol/nips/blob/master/40.md
- Prior plans: `docs/plans/groundhog-alpha6-2026-10-09.md`, `docs/plans/groundhog-gnome-messaging-2026-09-25.md`.
- Beads: `nostrc-ji2j` (Marmot agent finals), `nostrc-dsdu3.20` (Buzz workflow rows), `nostrc-p73qa` (bound GTK row creation).

## 16. Orchestration progress (integration branch `agent-activity`)

Child agents work on their own branches in separate worktrees, and the coordinator merges each one into `agent-activity`.

- [x] **A. DM core:** §12 items 0–2. Fixtures, shared types, DM parser/reducer, v17 ledger. Branch `agent-activity-dm-core`. Merged `5a4e64941` (nostrc-7al59.1).
- [x] **B. Advertisement:** §12 item 4. Preference, mode plumbing, kind-14 tag. Branch `agent-activity-advertise`. Merged `30659ab1d` (the integration branch does not ship before A2).
- [x] **A2. DM UI:** §12 item 3. Inbox routing, model, timeline merge, rows, version bump. Branch `agent-activity-dm-ui`. Merged `671ab1300` (nostrc-7al59.3).
- [x] **C. Live reasoning:** §12 item 5. Branch `agent-activity-live`. Merged `c3e32b5c9` (nostrc-7al59.4). Adds an opt-in relay-scope hook that surfaces held CLOSED notifications.
- [x] **D. Marmot upgrade:** §12 item 6. Branch `agent-activity-marmot`. Merged `77709cfd4` (nostrc-7al59.5). No owner+agent or `full_activity` signal exists, so rows follow group visibility.
- [ ] Protocol review (`nostr-protocol-smells`) and affected `scripts/test-gate.sh` run on the integrated branch.
