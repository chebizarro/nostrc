# Critique: Groundhog Buzz Relay Support plan (2026-12-07)

## Context / scope

- **Plan under review:** `docs/plans/groundhog-buzz-relay-support-2026-12-07.md` (§ references below point to it).
- **Baseline:** the generated plan inside `prompt-exports/oracle-plan-2026-12-07-233221-plan-buzz-relay-supp-7cb8.md`, lines 148–309. In this document, "export §x" means that baseline.
- **Code checked:** Buzz at `/Users/bizarro/Documents/Projects/Third Party/buzz` (HEAD `88e740075`, 2026-12-07), `buzz-app` next to it, and Groundhog at `gnome/groundhog/`. Buzz paths are relative to the Buzz checkout. Groundhog paths are relative to `gnome/groundhog/`.
- **Out of scope:** the §2 owner decisions. I only spot-checked the specific seams named in each finding; I did not explore the codebases broadly.

Each finding gives the plan section it applies to, the evidence, and the correction.

---

## 1. Export content the plan dropped or weakened

**1.1 — §9 W0: the plan no longer says what to do when a W0 check fails.**
- **Evidence:** Export §6 step 1 says to validate "against checked-out source **and a local Buzz relay**". It also says: "**Fix only the affected boundary if one fails.** Land fixtures and independent codec tests first; **no feature exposed**." Plan W0's *Done when* column keeps the three verifications (kinds ≥ 40000 reach `GhRelayScope`, tagless reactions survive the matcher, `search` survives filter serialization). It drops the local-relay requirement and the failure action.
- **Correction:** Add to W0: "Verify against the checked-out source and a local Buzz relay at the recorded revision. If one of these checks fails, fix only that boundary, inside W0, with a regression test. Expose no feature."

**1.2 — §5.5 presence cadence: the "or slower" clause is gone, and the content shape is stricter than the relay.**
- **Evidence:** Export §3.5 says to "refresh no faster than half that TTL **unless the peer contract requires a slower cadence**." The plan keeps only the half-TTL rule.
- **Evidence:** The plan's §4.1 says presence content is `online`/`away`/`offline`. Buzz's `NOSTR.md:66` says presence carries an "arbitrary status string (truncated to 128 chars)", and `offline` clears it.
- **Correction:** Restore the slower-cadence clause. The 20001 codec should accept any status string of up to 128 characters. Map unknown values to a neutral "active" state, treat `offline` as clearing, and never display the raw string with markup.

**1.3 — §5.4 Search: the export's caveat about other kinds was dropped instead of narrowed.**
- **Evidence:** Export §3.4 says "rich/other kinds need not appear." The plan's §12 correction to `[9, 40002]` is right (see 3.4), but it removes the caveat entirely. Buzz indexes `40008`, `45001` and `45003` too.
- **Correction:** Keep the label and say that diff messages and forum posts are deliberately excluded from Groundhog results.

**1.4 — §5.3 DMs: "using the verified command codec" for 41012 was dropped, and §7 then misclassifies 41012.**
See finding 2.3.

---

## 2. Under-specified seams, contradictions, incorrect references, missing dependencies

**2.1 — §5.4 Threads vs §5.7: "separate from `reply_to`" and "reuse `messages.reply_to`" contradict each other.**
- **Evidence:** `src/app/gh-message.c:605-636` (`read_reply_id`) already fills `reply_to_id` for every NIP-29 message. It uses the marked `reply` `e` tag if present, otherwise the first `q`, otherwise the last unmarked `e`. It only accepts lowercase hex (`lower_hex64`). The store persists that value as `messages.reply_to` (`src/store/gh-store.c:3223-3237`).
- **Consequences for Buzz kind 9:**
  - The generic path already stores the thread parent for marked replies.
  - A quote (`q`) with no `reply` marker lands in the **same column**.
  - A mixed-case `e` gets no parent at all, even though §5.4 edit rules say to normalize case.
  - "Reuse `reply_to` for the verified Buzz parent" therefore cannot tell thread replies from quotes on restore.
  - Every thread reply would also get the generic quoted-reply affordance.
- **Correction:** Decide one of these:
  - (a) Add a separate v16 column or table for the Buzz thread parent (`buzz_thread_parent`, plus a partial index), and leave `reply_to` generic.
  - (b) Keep `reply_to`, but derive the thread relation from `raw_json` through the Buzz codec on admit and restore, and index on that derived column.

  Either way, state whether the generic reply/quote preview is suppressed for thread replies in managed rooms. Fix §5.7, §7 (store row) and the `groundhog-buzz-store` cases to match.

**2.2 — §5.4 "Review `seen` and reaction unique keys" is left open, and it conflicts with §8 "v16 is additive."**
- **Evidence:** In `src/store/gh-store-schema.c`:
  - `messages` is already room-scoped: `UNIQUE (conversation_id, backend_msg_id)` (`:62`).
  - `seen (ns, id)` (`:67-71`) is not used by the NIP-29 path. Only `src/app/gh-app-outbox.c` calls the seen API.
  - The real global keys are `reactions.reaction_msg_id TEXT NOT NULL UNIQUE` (`:381`) and `pending_reactions.reaction_msg_id UNIQUE` (`:395`).
  - `reaction_tombstones` is already `UNIQUE(reaction_msg_id, room_id, sender_pubkey)` (`:405`).
- **Correction:** Replace "review" with a decision:
  - **Either** add a v16 SQLite table rebuild of `reactions` and `pending_reactions` with `(conversation_id|room_id, reaction_msg_id)` uniqueness. That is not purely additive, so update the §8 rollback text and add rebuild/upgrade cases to `groundhog-buzz-store`.
  - **Or** explicitly accept that the cross-relay collision affects reactions only, and drop the §6 row's "no cross-suppression" promise for reactions.

  Also say that Buzz reactions reuse the existing `pending_reactions`/`reaction_tombstones` machinery, and that `buzz_event_tombstones` covers only edit and original deletions. Otherwise there are two tombstone authorities for kind 5.

**2.3 — §7 (`gh-nip29-outbox`/`template` row) and §5.3: 41012 is not an `h`-less command.**
- **Evidence:** `crates/buzz-cli/src/commands/dms.rs:121` reads "Hide a DM channel — sign and submit a kind:41012 event with h-tag". `crates/buzz-test-client/tests/e2e_nostr_interop.rs:1444-1447` publishes `41012` with `["h", <dm uuid>]`. The SDK builders have no 41012 builder.
- **Correction:** §7 should read "41010 (no `h`) is encoded in `gh-buzz-wire`". Specify 41012 as: kind 41012, empty content, exactly one `h` set to the DM UUID, published with `GhRelayPublish` like 41010 (not through the durable outbox), and confirmed only through 30622. Add the positive fixture to `groundhog-buzz-wire`.

**2.4 — §9 ordering: DM channels become visible (W3/W4) before the privacy label and hide-state gate land (W5).**
- **Evidence:** In §5.3, the W3 own-membership reconciliation queries `#t:[…, dm, …]`, and "signed membership evidence opens a room". §5.6, delivered in W4, shows a "Direct Messages" section per Workspace. The plaintext label, the 30622 initial-read gate ("do not list DMs before the initial visibility read completes", §5.7) and the DM UI are all in W5. §9 says each item lands independently, so `main` would show unlabelled, unfiltered Buzz DMs between W4 and W5.
- **Correction:** Either have W3 adopt only non-`dm` types and add `dm` adoption in W5, or move the privacy label and the 30622 initial-read gate into W4. The W4 *Done when* should assert that no DM room is shown.

**2.5 — §5.2 / §6: the `AUTH_REFUSED` wording "allowlist or token restriction" is wrong.**
- **Evidence:** A relay-tag mismatch fails inside `verify_nip42_event` (`crates/buzz-auth/src/nip42.rs:68-75`). It is answered with the same generic `auth-required: verification failed` (`crates/buzz-relay/src/handlers/auth.rs:731`, `:1084`) that the plan attributes to the allowlist.
- **Correction:** `AUTH_REFUSED` must cover allowlist, relay-URL mismatch and signature failures alike. Use wording such as "This relay refused this account's sign-in", and do not suggest an allowlist cause.

**2.6 — §5.2 Auth purpose: `GH_AUTH_PURPOSE_BUZZ_WORKSPACE` has no stated behavioural difference from `GROUP`.**
- **Evidence:** `src/app/gh-auth-policy.c:28` already maps `GROUP` to `GH_RELAY_AUTH_ACCOUNT`. The plan says the new purpose "maps to account AUTH and **not** to trusted-private-address provenance". `GROUP` does not grant that provenance either.
- **Correction:** Name the concrete policy difference: destination provenance from `buzz_workspaces`, the consent record, deny-list handling, and how it is shown in privacy UI or logs. If there is no difference, reuse `GROUP` and drop the purpose from W1 and `check_privacy.py`.

**2.7 — §5.2 Network policy vs §10 manual smoke: local relays are reachable in one and blocked in the other.**
- **Evidence:** §5.2 applies public-only, non-redirecting checks to Workspace NIP-11 and HTTP, says "not trusted-private-address", and calls the loopback fixture "a test seam, not a production exception". §10 runs the manual smoke against a "local Buzz relay". `GhNetHttp` already has a user-controlled local-network switch (`src/net/gh-net-http.h:59`, `gh_net_http_allows_local_network`), and its `public_only` flag exists per request (`:153-156`).
- **Correction:** Decide whether explicitly added Workspaces honour the existing local-network setting. Recommendation: yes, because they are user-chosen destinations, not third-party URLs. Otherwise the §10 smoke and self-hosted LAN deployments cannot work. Apply the same rule to WebSocket, NIP-11, claim, `/query` and media.

**2.8 — §5.6 / §7: the owner of the global New Message suggestions is missing from the file table.**
- **Evidence:** §5.6 filters Workspace rooms out of "global New Message suggestions". `src/ui/gh-new-message-page.c` also references sidebar and conversation state, and it is not listed in §7 or W4.
- **Correction:** Add `src/ui/gh-new-message-page.c` to §7 and to W4's key files.

**2.9 — §5.5 Media errors: the plan doesn't say which HTTP API uploads use.**
- **Evidence:** `gh_net_http_send_async` accepts only `GET`/`PUT`/`HEAD`. Any non-2xx answer becomes `GH_NET_HTTP_ERROR` carrying the status code and `X-Reason`, and the body is discarded (`src/net/gh-net-http.h:132-160`). §5.2 adds a structured `{status, body}` API only for JSON POSTs.
- **Correction:** State whether `PUT /media/upload` uses the existing `send` (status plus `X-Reason` only) or the new structured API. Map 401/403/413/503 to local strings. If the structured API is used, it must allow `PUT`.

---

## 3. Details the code disproves, or that a simpler design replaces

**3.1 — §5.1 Invite policy gate, §11 Q1: the policy contract is already pinned in source. Close the open question.**
- **Evidence:** The routes in `crates/buzz-relay/src/router.rs`:
  - `GET /api/join-policy` (`:547`) returns `{"policy":{terms_markdown, privacy_markdown, age_attestation_required, version}}`, or `{}` when no policy is configured (`api/invites.rs:161-173`).
  - `GET /api/join-policy/{terms,privacy}` serves HTML pages (`:175-195`).
  - `POST /api/invites/accept-policy` (`router.rs:126`, marked "Pre-membership policy gate — **no NIP-98 principal yet**") takes `{code, policy_version, age_confirmed}` (`api/invites.rs:148-158`) and returns `{"receipt": …}` (`:247-274`). Errors use `api_error` codes such as `join_policy_not_configured` (`:208`, `:255`).
  - The policy is relay-wide (`state.config.join_policy`), not per invite.
- **Correction:**
  - Replace the gate row and §11 Q1 with this contract and freeze it as a fixture.
  - `accept-policy` is an **unsigned** JSON POST. §7's "`gh-buzz-http` owns NIP-98 invite/policy" must not sign it.
  - Render the terms Markdown through the existing safe Markdown path, require age confirmation only when `age_attestation_required` is set, and pass the receipt as `policy_receipt` to the claim.
  - The fallback "stop before claim" remains only for an unrecognized envelope.

**3.2 — §5.1 AUTH URL gate, §11 Q2: the relay-tag contract can be read from source. Close the question and add a URL rule.**
- **Evidence:** The expected tag is `<ws|wss taken from the operator's config>://<tenant host, which is the Host header including any port>` with an empty path (`crates/buzz-relay/src/api/bridge.rs:705-712`, test `:4562-4574`). The comparison normalizes only a trailing slash and `localhost`/`::1` → `127.0.0.1` (`crates/buzz-auth/src/nip42.rs:19-33`, `:74`).
- **Correction:**
  - (a) At add time, reject a Workspace URL with a non-root path, because AUTH can never succeed there.
  - (b) Keep "send the URL connected to".
  - (c) Document that a TLS-terminating proxy whose operator config says `ws://` refuses every `wss://` client. Groundhog reports this as `AUTH_REFUSED` (see 2.5) and does not retry with another scheme.

**3.3 — §5.5 Ephemeral state, §11 Q4: kind 40902 is not delivered over WebSocket, and live presence is node-local.**
- **Evidence:** The relay synthesizes 40902 (and stored-style 20001) answers only on the authenticated HTTP `POST /query` (`router.rs:471`). It does this when every filter is a single kind of `[20001]` or `[40902]` with `authors` (`api/bridge.rs:3217-3245`, called at `:1997`). An empty result is an authoritative "all offline", and a Redis failure is an error, not an empty answer. `NOSTR.md:66-68` says typing fan-out is multi-node "unlike presence fan-out". In multi-node deployments, the plan's WebSocket 20001 scope therefore misses peers on other nodes.
- **Correction:** Initial presence uses `gh-buzz-http` `POST /query` with `kinds:[40902]` and roster `authors` in bounded batches. Verify the relay signature. Treat an error as "presence unavailable", not "all offline". Refresh on Workspace selection and roster replacement only; that is event-triggered, not polling. Live 20001 updates the map. Move the presence query into W9's `gh-buzz-http` scope and add the route to the relay double (see 4.3).

**3.4 — §12 search kinds `[9, 40002]`: confirmed. Keep it.**
- **Evidence:** `SEARCHABLE_KINDS = EDIT_GOVERNED_KINDS = [9, 40002, 40008, 45001, 45003]` (`crates/buzz-db/src/store/search_outbox.rs:31-41`; `crates/buzz-core/src/media.rs:7`). `buzz-app` searches `[9, 40002, 40008]` (`buzz-app/src/app/shell/useSearchMessages.ts:66`). The same constant explains §5.4's "five-kind" effective-edit filter.
- **Correction:** None, apart from the label in 1.3. Optionally cite `media.rs:7` in §5.4 as the source of the five kinds.

**3.5 — §12 UI-owner correction: confirmed.**
- **Evidence:** There is no `src/ui/gh-sidebar-page.*`. `src/app/gh-shell.c` and `src/app/gh-window.c` both reference the sidebar, and `data/groundhog.gresource.xml` exists.
- **Correction:** None, apart from 2.8.

**3.6 — §8 Versioning: recommending 0.14.0 conflicts with the manifest's fold-into-unreleased practice.**
- **Evidence:** `VERSION_MANIFEST.md:256` shows Groundhog Declared `0.13.1` with latest release `0.12.1-alpha8`, so 0.13.x is unpublished. The manifest's recorded decisions repeatedly fold MINOR-class additions into an existing unreleased minor (`VERSION_MANIFEST.md:9`, `:15`, `:216`, `:224`). The plan's list of version sources does match that row, including the metainfo file.
- **Correction:** Record "no bump: MINOR-class functionality and schema v16 fold into unreleased 0.13.x" if 0.13.x is still unpublished at W11. Use 0.14.0 only if a 0.13.x tag ships first. Make W11 re-check this instead of fixing 0.14.0 now.

---

## 4. Problems missing from both the export and the plan

**4.1 — AUTH outcome is terminal per WebSocket connection, which affects claim, re-admission and refusal evidence.**
- **Evidence:** After a failed AUTH, any further AUTH on the same socket gets `auth-required: authentication already failed`. After a success, it gets `auth-required: already authenticated` (`crates/buzz-relay/src/handlers/auth.rs:529-556`).
- **Impact on the plan:**
  - Under §5.2, after `joined`/`already_member`, a regained membership, or a signer approval following a refusal, the "fresh authenticated read" fails on the old connection.
  - `GhRelayPublish`'s lazy-AUTH retry on that socket produces a refusal that says nothing about membership.
- **Correction:** In §5.2:
  - After a claim, membership change or key epoch reset, close and reopen the Workspace URL's connection, including every scope on it, before the admission probe.
  - Capture the **first** refusal reason per connection as the AUTH-refusal evidence.
  - Classify `already failed`/`already authenticated` as non-evidence.
  - Add a `groundhog-buzz-service` case: refusal → claim → reconnect → READY.

**4.2 — Kind 40003 content semantics are not pinned.**
- **Evidence:** Buzz treats an edit's **content** as the replacement text of the target ("its content replaces the text of the message its first valid `e` tag names", `crates/buzz-db/src/store/search_outbox.rs:42-44`). §4.1 lists only the edit's tags, and §5.4 covers `imeta`.
- **Correction:** In the `gh-buzz-wire` 40003 codec, state that content is the full replacement body. Pin the 64 KiB cap shared with kind 9, and whether empty content is valid. Add both cases to the fixtures.

**4.3 — §10 relay double: the HTTP routes the plan depends on are not listed.**
- **Evidence:** §10 lists WebSocket behaviours plus "authenticated media". W3, W7 and W9 also need `POST /api/invites/claim` (with NIP-98 body/URL verification and replay rejection), `GET /api/join-policy`, unsigned `POST /api/invites/accept-policy`, and `POST /query` for both strong effective-edit and presence snapshots. `tests/nip29/nip29-relay.h` already serves HTTP for NIP-11, so it can host them.
- **Correction:** Add these routes to the opt-in Buzz rules in §10. Each needs controllable status and body, a held response (for lost-response tests) and a request-capture assertion.

**4.4 — Claim/probe and Workspace removal race.**
- **Evidence:** §5.2 records `claim_pending` before the POST. §5.7 "Removal" cancels queued operations and deletes the record. The plan doesn't say what happens when a claim POST is already on the wire.
- **Correction:** Removal cancels the HTTP request. A late `joined` result is discarded by the access-epoch fence and must not recreate the record. The release notes or UI copy should say that the invite use may have been consumed.

---

## 5. Questions that would change the design or implementation order

1. **Local and LAN Buzz relays (2.7).** Should explicitly added Workspaces follow the existing local-network setting? This decides whether §10's local smoke and self-hosted use work at all, and it sets the purpose and `public_only` choices in W1.
2. **Thread-parent storage (2.1).** A separate column, or `reply_to` plus a derived relation? This decides whether v16 gains a column, and it changes W2/W6 scope.
3. **Reaction uniqueness (2.2).** Rebuild `reactions`/`pending_reactions` in v16, or accept the reaction-only collision? This decides whether v16 stays additive, along with the rollback text in §8.
4. **DM exposure ordering (2.4).** Hold `dm` adoption until W5, or move the label and 30622 gate into W4? This changes the W3/W4/W5 boundaries.
5. **Policy terms presentation (3.1).** Render `terms_markdown` and `privacy_markdown` in-app with the safe Markdown path, or hand `/api/join-policy/terms` to the system browser? The second is an explicit page fetch, which §5.2's "a pasted link is never fetched as a page" doesn't cover.
6. **Version decision (3.6).** Is 0.13.x expected to be tagged before this work lands? If not, there is no bump and W11 shrinks.
