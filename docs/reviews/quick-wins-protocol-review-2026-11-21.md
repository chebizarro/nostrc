# Nostr Protocol Audit — qw-integration `f55f97f00..HEAD`

Report only. Worktree: `.repoprompt-worktrees/nostrc/qw-integration`. Checklist: the `nostr-protocol-smells` taxonomy (A–J).
No source, bd, or git state was changed.

## Context / Scope

The diff merges five quick-fix lanes: `qw/core`, `qw/apps`, `qw/groundhog` (plus a follow-up), `qw/libmarmot` and `qw/signet-fips`. It touches 169 files. I reviewed these relay- and protocol-touching files line by line:

| Area | Files |
|---|---|
| libnostr | `src/relay.c` (COUNT/CLOSED payloads), `src/utils.c` (URL normalization) |
| nostr-gobject | `src/nostr_pool.c` (multi-sub weak pool), `src/nostr_relay.c` (disconnect marshalling) |
| NIPs | `nips/nip29/src/nip29.c`, `nips/nip5f/src/core/sock_client.c` |
| Testing | `Testing/src/mock_relay.c`, `Testing/src/mock_relay_server.c` |
| Groundhog | `net/gh-relay-soup.c` (EOSE-gated backoff), `relay/gh-relay-scope.c`, `app/gh-outbox.c` (manual retry), `app/gh-dm-inbox.c` and `ui/gh-inbox-status.c` (inbox error exposure), `app/gh-message.c` (future-timestamp bound), `mls/gh-mls-service.c` (backfill dedup, Welcome guard), `net/gh-net-http.c` |
| relayd | `session/session_outbox.c/.h`, `session/session_federation.c` |
| signet | `src/relay_pool.c`, `src/nip46_server.c`, `src/mgmt_protocol.c` |
| Tests | I searched the added test lines for sleep, timeout and iteration primitives |

## Verdict

**No blocking (Critical or High) regressions.** None of the changes adds polling, timeout-based closes, ignored OK/CLOSED/AUTH frames, broken EOSE boundaries, or reconnects without backoff or resubscribe. Several changes improve protocol behavior (see "Good patterns"). Three Low-severity items follow.

Top risks (all Low): no backoff reset for relays that never send EOSE; the explicit DISCONNECTED signal can be lost when a relay is disposed right after disconnect; replay accounting for NIP-46 requests that fail to decrypt.

## Findings (regressions introduced by this diff)

### [1] Backoff never resets on a relay that does not send EOSE (Low, category A/H)
`gnome/groundhog/src/net/gh-relay-soup.c:scope_message:213-219` and `schedule_retry:185-197`.

- **Observed:** `retry_seconds = 1` moved from `on_ws_connected` (old line ~358) to the matching-EOSE branch. This is the intended fix (nostrc-81ad): a relay that accepts the upgrade and then drops or CLOSEDs at once can no longer hold the client in a 1 s reconnect loop.
- **Side effect:** a relay that keeps a healthy REQ open but never sends EOSE never resets the backoff. One example is a relay that answers `CLOSED` and is then resubscribed through `gh_relay_soup_scope_resubscribe` (line 515), where every new REQ is CLOSED again. NIP-01 relays should send EOSE, so this is rare. For such a relay, each later disconnect waits on the doubled delay, up to `RETRY_MAX_S` (30 s) × U(0.5, 1.5) ≈ 45 s, even after hours of a stable connection.
- **Consequence:** slower recovery on non-conforming relays. This is not a correctness bug.
- **Fix (optional):** keep the EOSE reset, and also reset when a connection has stayed open past a stability window. Do this in `on_ws_closed`, by comparing the connect time with now before calling `schedule_retry`. That timer is a legitimate backoff timer (category I), not a stand-in for message delivery.

### [2] Explicit DISCONNECTED is deferred and lost if the relay is disposed first (Low, needs review, category C/lifecycle)
`nostr-gobject/src/nostr_relay.c:gnostr_relay_disconnect:1094-1112` and `set_state_on_main_thread:333-349`.

- **Observed:** the DISCONNECTED emission is no longer synchronous. It is queued as an idle with serial `S` and barrier `S-1`. `set_state_on_main_thread` emits only when `!self->disposed`.
- **Why it is right:** it fixes signals being emitted off the main context (nostrc-kbfe). Ordering against later CONNECTING/CONNECTED idles still holds, because same-priority idles run FIFO.
- **What changed:** a caller that runs `gnostr_relay_disconnect(relay); g_object_unref(relay);` on the main thread, and holds the last ref, used to get `state-changed`/`disconnected` emitted. Now the idle finds the relay gone or disposed, and nothing is emitted. A listener that tears down per-relay subscription state on `disconnected`, such as the pool or multi-sub `relay_state_changed` handler, no longer sees the final transition in this pattern.
- **Consequence:** per-relay bookkeeping can go stale in listeners that do not also handle relay removal. I did not find such a listener in this diff, so this is marked needs-review.
- **Fix:** when `disconnect` is called on the owner context (`g_main_context_is_owner(g_main_context_default())`), emit synchronously as before. Defer only from other threads.

### [3] NIP-46 requests that fail to decrypt no longer pass through replay or time-window checks (Low, category F)
`signet/src/nip46_server.c:signet_nip46_server_handle_event:491-536, 711-731, 953-969`.

- **Observed:** `signet_replay_check_and_mark_scoped` now runs only when `dec_ok && parse_ok`. The intent (nostrc-2h11s) is to keep garbage from using up replay capacity. Undecryptable, malformed, too-old or far-future envelopes are no longer marked or bounded, so every delivery is NIP-44-decrypted again. Each one still produces a signed, encrypted `decrypt_failed` or `invalid_request` reply, which goes through `signet_relay_pool_publish_reply`.
- **Effect:** reply volume is the same as before (previously the second and later copies got `replay_duplicate` replies). What is new is that stale or future garbage gets a fresh `decrypt_failed` reply instead of a timestamp rejection, and that the decrypt runs on every copy.
- **Consequence:** a small CPU and reply-amplification surface for unauthenticated junk. There is no correctness impact on valid requests. Valid requests are still deduplicated, scoped to the signed author, and refused fail-closed (`replay_full`) when the cache is full. Side effects are now gated on `rr == SIGNET_REPLAY_OK` (line 556), which tightens idempotency.
- **Fix (optional):** apply the cheap `created_at` window check before decrypting. Do not send a reply at all for envelopes that fail to decrypt, because there is no request id to answer.

## Changes reviewed with no smell introduced

- **libnostr `relay.c:584`:** a rejected COUNT send now frees its value.
- **libnostr `relay.c:2368-2411`:** the CLOSED reason is received into a buffer and freed. This is leak-only; the EOSE/CLOSED/done select semantics are unchanged.
- **libnostr `utils.c:nostr_normalize_url`:**
  - Only the scheme and host are lowercased; path, query and userinfo keep their case.
  - Unknown schemes are preserved.
  - `localhost` now needs a word boundary.
  - Trailing `/` is stripped only when there is no query or fragment.
  - Relay-URL dedup keys stay stable for the common forms and follow RFC 3986 for paths. The default port (`:443`) is still not stripped; that was already the case before this diff.
- **nostr-gobject `nostr_pool.c:1444-1532`:** the multi-sub keeps a weak pointer to the pool and removes it on close. There is no subscription or resubscribe change.
- **nostr-gobject `nostr_relay.c` state reads:** they now use atomic `gnostr_relay_get_state()`. Publish, AUTH and connect gating is unchanged.
- **nip29:** opaque, case-sensitive group ids are preserved, so `#h` filters will match relay-issued ids. Not a protocol smell.
- **nip5f:** socket path length checks and closing fd 0. Local transport only.
- **Mock relay:** lifecycle flags are now atomic. Tag-filter matching is done by direct key lookup and is equivalent for single-letter tags, so mock OK/EOSE/CLOSED behavior is unchanged.
- **Groundhog `gh-outbox.c:1709`:** a manual retry always looks up recipients again (`gh_outbox_retry` clears `targets_fresh` at line 2440). It is event-driven, and the new test checks that a final `OK false "blocked:"` from the old target is respected (`count_opens(BOB_A) == 1`).
- **Groundhog `gh-relay-scope.c`:** a test hook for the seen-limit only. Production dedup is unchanged.
- **Groundhog `gh-mls-service.c:3279-3302`:** buffered backfill is deduplicated by `event_id`, independently of the 4096-entry scope window. It is cleared on flush and on unsubscribe.
- **Groundhog Welcome guard (lines 6577-6581):** Welcomes for an inactive or different account are rejected.
- **Groundhog `gh-message.c:816`:** a ±600 s future bound on MLS inner `created_at`. It is local validation, not a timer.
- **Groundhog inbox status:** `UNREACHABLE` is now derived from "every subscription relay failed" (`state == ERROR && error == NULL`) instead of "has URLs". UI mapping only.
- **relayd:** NIP-09 cancellations and supersessions now notify observers for each event, after the commit and after the lock is released. This improves observability of settlement and does not change delivery or OK handling.
- **signet `relay_pool.c`:**
  - The middleware frees the transferred event on every path, including rejected ones. I checked this against `simplepool.c:pool_deliver_batch` ownership.
  - Filter shells are freed after the move-add. `nostr_filters_add` zeroes the source, so this is safe.
  - `signet_relay_pool_handle_event_json` now parses once with `nostr_event_deserialize_compact` and verifies the signature before dispatching. It also passes `event_json` through.
- **signet `mgmt_protocol.c:1399-1443`:** the replay identity is the seal-authenticated rumor id, not the randomized outer gift-wrap id. This makes management rumors re-wrapped under new gift-wrap ids idempotent, which improves category F.
- **Tests:** none of the added lines use sleep. The new relay tests wait on conditions (`wait_for_count(&seen.eoses, 1)`, `wait_at_least(&relay.closed_sockets, 2)`, `wait_for_emission`, `gh_test_spin_until`). The only deadlines are failure bounds (`go_with_deadline` with "EOSE completes catch-up", `SO_RCVTIMEO` 12 s, CTest `TIMEOUT 30`). No category J regressions.

## Good patterns introduced

- The backoff reset is tied to a protocol event (a matching-`sub_id` EOSE), not to the transport upgrade.
- Dedup by event id in the MLS backfill buffer; the rumor-id replay key in signet management.
- NIP-46 replay scoped to the authenticated author; it refuses when full instead of evicting live ids, and side effects run only after a replay OK.
- The signature is verified on the direct signet dispatch path before anything reaches higher layers.
- Settlement transitions in the relayd outbox can now be observed per event.

## Pre-existing smells (brief, not introduced here)

- `libnostr/src/relay.c:2410-2416` (`nostr_relay_query_sync`): on `CLOSED`, the reason is discarded and partial results are returned as success. There is no AUTH-then-re-REQ for `auth-required:`. (C)
- `signet/src/nip46_server.c:711-713`: when relays deliver the same valid request more than once, the second and later copies get a `replay_duplicate` error reply with the same `req_id`. A client that takes the last reply can see an error for a request that succeeded. Fix: stay silent on duplicates. (F/C)
- `gh-relay-soup.c`: a relay that sends EOSE and then drops the socket still reconnects at about 1 s and backfills again each time. Behavior is unchanged from before; it is only narrower now. (A)
- `nostr_relay.c:on_core_state_changed` vs `gnostr_relay_disconnect`: a core CONNECTED that races an explicit disconnect can still be emitted after DISCONNECTED. The barrier window has the same shape as before. (lifecycle)
- `nostr_normalize_url`: default ports are not stripped, so `wss://h:443` and `wss://h` are separate relay keys. (H)

## Suggested order

1. Finding [2]: emit synchronously on the owner context. It is cheap and removes the lifecycle ambiguity.
2. Finding [1]: add a stability-window backoff reset alongside the EOSE reset.
3. Finding [3] together with the pre-existing NIP-46 duplicate reply: check the time window before decrypting, and send no reply for undecryptable or duplicate requests.
4. Pre-existing: surface the `CLOSED` reason from `query_sync`, and handle AUTH-then-re-REQ.
