# Open-bugs lanes review — `75634e1de..383e51af5` (2026-11-22)

## Context / Scope

- **Range:** `git -C .repoprompt-worktrees/nostrc/bug-integration diff 75634e1de..383e51af5`: 69 commits, 175 files, from five lanes (core, apps, groundhog, libmarmot, signet-fips).
- **Mode:** report only. I didn't build, run tests, write to bd, or touch git state. Another agent was running tests in the same worktree. Line numbers refer to the worktree at `383e51af5`.
- **Lens 1, Nostr protocol** (the `nostr-protocol-smells` taxonomy A–J):
  - libnostr relay and subscription lifetimes
  - nostr-gobject pool and subscription ordering
  - NIP-29 snapshot merge
  - nostrdb/relayd replaceable queries
  - Groundhog relay, net, auth and outbox
  - Signet relay pool and NIP-46 replay
- **Lens 2, MLS correctness and security in libmarmot:**
  - Welcome leaf validation and the refusal of legacy trees
  - Add compatibility checks
  - per-group inner-event dedupe
  - the sender high-water mark (send guard)
  - deferred-Commit attribution
  - the nostrdb Welcome store and group record v2
- Only problems **introduced by this diff** are listed. Things that were already there are mentioned only where the diff makes them reachable.

## Summary

| Severity | Count |
|---|---|
| Blocking | 0 |
| Major | 2 |
| Minor | 7 |

Top risks:
1. On nostrdb-backed libmarmot installs, Welcomes that were already accepted or declined come back as **pending invitations** after upgrade (M1).
2. relayd's new superseded-version filter fails the **whole REQ/COUNT** once one coordinate has 256 or more stored versions. Any author can trigger this against broad queries (M2).

---

## Findings

### Major

#### M1 — Legacy nostrdb Welcome records lose their accepted/declined state and reappear as PENDING
- **Lane / bead:** libmarmot, `nostrc-d1oq` ("run the nostrdb storage backend in the contract test and fix it")
- **Where:** `libmarmot/src/storage_nostrdb.c:994` (legacy branch of `deserialize_welcome`) and `:1108–1137` (`ndb_pending_welcomes`)
- **What changed:**
  - Before this diff, `ndb_save_welcome` stored only `event_json`, so the `state` written by accept, decline and fail (`welcome.c:1005`, `:1121`, `:1258`, `:262`) was thrown away.
  - What *did* record the outcome was `ndb_save_processed_welcome`, which writes a `wproc` marker keyed by the welcome id as well as the wrapper id (`storage_nostrdb.c:~1250`).
  - The old `ndb_pending_welcomes` skipped any Welcome that had a `wproc` marker under its id.
  - The new code:
    - decodes every legacy (JSON-only) record with `state = MARMOT_WELCOME_STATE_PENDING`;
    - filters only on `w->state`;
    - never checks `wproc` again.
  - `ndb_find_welcome_by_event_id` also reports these legacy records as PENDING.
- **Failure scenario:**
  1. A user accepted (or declined) an invitation while running a pre-d1oq build on the nostrdb backend.
  2. After upgrading, `marmot_get_pending_welcomes` lists that invitation again.
  3. Accepting it re-runs the Welcome against a group the user already joined, or brings back an invitation they deliberately declined.
- **Fix:**
  - In the legacy branch, look up `wproc(<welcome id>)` in the same read transaction and map its state byte to ACCEPTED, DECLINED or FAILED.
  - Or migrate legacy records to v1 once, when the database opens.
  - Add a contract-test case that writes a legacy record together with a `wproc` marker.

#### M2 — `note_is_current` turns a crowded coordinate into a whole-query failure, and any author can trigger it
- **Lane / bead:** core, `nostrc-btzb` ("hide superseded replaceable versions in queries")
- **Where:** `components/nostrdb/src/nostrdb_storage.c:376–410`, called from `ndb_query_next` (`:457`) and `ndb_count` (`:505`)
- **What changed:**
  - Each result of kind 0, kind 3, kinds 10000–19999 or kinds 30000–39999 now runs a nested coordinate query.
  - That query is capped at `COORDINATE_CAP = 256` and covers `since = note.created_at`, so it returns every version at or after this one.
  - When the cap is hit, it returns `-EOVERFLOW`. `ndb_query_next` passes that up as a hard error, which ends the iterator for **all** remaining results.
- **Failure scenario:**
  - An author publishes 257 increasing versions of `30023:<pk>:slug`. relayd accepts each newer version and nostrdb keeps the old ones.
  - From then on, any broad REQ whose newest-first scan reaches one of the old versions errors out, so the client gets CLOSED or no EOSE instead of the other authors' events. Example: `{"kinds":[30023],"limit":500}`.
  - The same happens with no spam at all for an addressable with an empty `d`: the coordinate filter then has no `#d`, so it gathers the author's events of that kind for **every** `d`.
  - `ndb_count` drops to `rc = 0` in the same way.
- **Why it matters (protocol):** a single author's data turns a relay-wide REQ into a failure (category C/E: the relay stops answering correct filters). The code comment says it prefers an error to false completeness, but that trade-off also fails queries the author doesn't belong to.
- **Fix options:**
  - Look for **one** newer version per coordinate (limit 1, newest first) and compare to that, instead of listing every candidate.
  - Or, on overflow, treat the note as superseded and skip it.
  - Always add `#d` for addressables, using an empty-string tag match for an absent `d`, so other identifiers aren't pulled in.

### Minor

#### m1 — Groundhog resets the relay backoff on *any* matching EVENT, including replayed stored events
- **Lane / bead:** groundhog, `nostrc-j9o4h`
- **Where:** `gnome/groundhog/src/net/gh-relay-soup.c:223`
- **Problem:** `retry_seconds = 1` runs on every EVENT that matches the sub id. Suppose a relay streams stored history and then drops the socket without sending EOSE (common with rate-limit kicks). The ladder never grows, so Groundhog reconnects and resends the REQ about every second (taxonomy I: the backoff is defeated by replay).
- **Fix:** reset only on EOSE, on an EVENT newer than the REQ's `since` cursor, or after the connection has stayed up for some minimum time.

#### m2 — Add compatibility checks run against the pre-Commit tree
- **Lane / bead:** libmarmot, `nostrc-wafb`
- **Where:** `libmarmot/src/mls/mls_group.c:3260` (`key_package_supports_group`), called at `:1707` and `:4392`
- **Problem:** RFC 9420 §7.3 step 4 compares each joiner with the members of the group it actually joins. The diff compares it with `group->tree` before the Commit. As a result:
  - a member removed in the same Commit can still veto an Add;
  - joiners added together are never checked against each other;
  - Updates in the same Commit are ignored.
- **Impact:** none today, because Marmot requires basic credentials everywhere (`leaf_node_validate`). It becomes wrong the day a second credential type appears, and it isn't what the spec says.
- **Fix:** evaluate the check against the provisional tree after the Commit's Removes, Updates and Adds have been applied.

#### m3 — Refusing a legacy (≤ 0.3.6) tree is indistinguishable from a forged Welcome
- **Lane / bead:** libmarmot, `nostrc-3hzu`
- **Where:** `libmarmot/src/mls/mls_welcome.c:780–801`
- **Problem:**
  - Unbound commit-leaf signatures, which is a legitimate older group, return the same `MARMOT_ERR_WELCOME_INVALID` as a tampered tree.
  - The library also writes `welcome invalid: ratchet tree leaf` to stderr.
  - So Groundhog can't tell the user "ask a member of this group to update". It can only report the invite as broken, and every new invitee to such a group fails the same way.
- **Fix:**
  - Return a distinct error, or set a result flag, when the only failure is the legacy unbound signature.
  - Drop the `fprintf` or send it through the library logger.

#### m4 — Deferred-Commit attribution credits only the last applied Commit's committer
- **Lane / bead:** groundhog, `nostrc-8gbp`; it uses the libmarmot API from `11bfccfb4`
- **Where:** `gnome/groundhog/src/mls/gh-mls-service.c:3969–3975` (`round_report`)
- **Problem:** `marmot_clear_pending_commit_with_results` can apply several deferred Commits in turn: the winner at the pending epoch, then later epochs. `round_report` keeps only `applied[n_applied-1]`. If Alice's Commit added a device at epoch N and Bob's Commit at N+1 was an Update, the refresh blames Bob for Alice's Add.
- **Fix:** walk every applied result. Attribute the departures and adds of each one to its own committer, as the live path does per message.

#### m5 — `nostr_subscription_fire()` now holds `sub_mutex` across a blocking enqueue
- **Lane / bead:** core, `nostrc-gf4j`
- **Where:** `libnostr/src/subscription.c:1145–1152` wraps `subscription_fire_locked()`. That calls `nostr_relay_write()` → `go_channel_send(write_queue)` at `libnostr/src/relay.c:2027`, which **blocks** while the queue is full despite the comment that says "non-blocking".
- **Problem:** while it waits, `sub_mutex` is held. That stalls:
  - the message loop's EVENT dispatch for that subscription (`subscription.c:485`);
  - `nostr_subscription_unsubscribe()`, `nostr_subscription_free()` and `nostr_subscription_free_async()` on the caller's thread, which is often the GTK main thread.
- **Severity:** `refire_since` already did this; plain `fire` is new. There is no deadlock while the writer thread makes progress, but a slow relay now spreads back-pressure into teardown.
- **Fix:** revoke under the mutex, but serialize the frame into a local buffer, drop `sub_mutex`, then enqueue. Re-check `unsubbed` after the enqueue and send CLOSE if it raced.

#### m6 — A test environment variable relaxes the production connect-time address policy
- **Lane / bead:** groundhog, `nostrc-c9wt`
- **Where:** `gnome/groundhog/src/net/gh-relay-net.c:105–108`
- **Problem:** `NOSTRC_TEST_ISOLATION=1` lets an *untrusted* `ws://` loopback destination skip the public-only enumerator and go to the GNostrRelay transport in the shipped binary. The exposure is small, since it is loopback cleartext only, but the policy switch is reachable from the environment.
- **Fix:** put this behind a compile-time test hook (`GH_*_TEST_HOOKS`, as used elsewhere in this diff), or have the test fixtures mark their URLs as account-owned.

#### m7 — Backfill ordering decrypts the remaining backlog again after every Commit
- **Lane / bead:** groundhog, `l3n7`
- **Where:** `gnome/groundhog/src/mls/gh-mls-service.c:2455–2460` (`retry_held`) and `:3274–3282` (`flush_backfill`)
- **Problem:** each `order_revision` bump runs `marmot_inspect_message_order` again on every remaining event that isn't known yet. Each call is a NIP-44/exporter decrypt plus a sender-data decrypt. A backlog of B events spanning C Commits costs O(B·C) decrypts on the main context, before `process_event` decrypts each event once more.
- **Fix:** re-inspect only events whose epoch is the one that just opened, for example by bucketing unknown events on their outer epoch hint or `h` tag. Or cap re-inspection to the same created-at second.

---

## Areas checked with no new defect found

These were checked against the source, not only the diff summary:

- **libnostr per-connection retirement leases** (`relay.c` `relay_connection_lease/unlease`, `relay_retire_connection`): the counts live on the connection and are guarded by the relay mutex. Retiring a connection waits only for leases on that connection. The reconnect candidate's lease is paired correctly.
- **OK waiter lifetime** (`relay_ok_waiter_*`): a caller reference plus a map reference. The detached failure iterator keeps the map reference. `try_send` into a capacity-1 channel avoids blocking under the relay mutex. When the last reference goes, late results are drained.
- **Reader adoption at exit** (`relay_message_loop_retire`, `goto read_again`): a connection published by `connect()` while the loop was running is adopted rather than orphaned. Adoption is refused when the relay is closing or cancelled.
- **Subscription fire/refire revocation** (`subscription.c`): `unsubscribe` and `free_async` revoke fire under `sub_mutex` before returning, so borrowed filters can safely be freed. See m5 for the cost.
- **Pool EOSE drains** (`nostr_pool.c`, `nostr_simple_pool.c`): EOSE is taken before draining events, so every stored EVENT queued ahead of EOSE is delivered first. `subscribe_many` caps the drain at the queue depth seen at EOSE.
- **gobject CLOSED, overflow and explicit-close ordering** (`nostr_subscription.c`): the relay's reason is captured before any local terminal is published. Overflow prefers a relay CLOSED that is already queued. `close()` is now asynchronous, and every in-tree caller (Groundhog `reset_subscription`, gnostr DM service, pool tracker, list adapter) disconnects its handlers first. I checked whether the monitor could spin when the context is cancelled without `close()`. It can't: only `close()` and the overflow path cancel a GNostr-owned core subscription.
- **NIP-29 equal-timestamp merge** (`nip29.c` `snapshot_should_replace`): it uses the *computed* canonical id, so a claimed low id can't win. Templates with no id can't take over an equal-time winner.
- **Signet re-fired REQ adoption** (`relay_pool.c`): superseded REQs on the same relay are closed through libnostr. The terminal required REQ is kept until its CLOSED notification has been sent. Removing the CONNECTED-time resubscribe is safe because libnostr's reconcile pass fires for relays that connect late (`subscribe_kinds` comment, `:1125`).
- **Signet junk replay before crypto** (`nip46_server.c`): the replay quota is charged to the signed outer author before NIP-44, and the reply is suppressed when the request is refused.
- **Groundhog AUTH timestamp refresh at dispatch, and reaction deletion ordering:** the deletion is queued before local removal (`gh_app_outbox_remove_reaction`). Durable admission is required before a reaction wrap is marked seen.
- **Send guard (high-water mark)** (`send_guard.c`): only two operations step our own chain, application messages (`mls_group.c:5152`) and self-Remove as a PrivateMessage (`:4186`), and both apply and record the guard. Commits go out as PublicMessage. Groundhog's snapshot scope is an allowlist that excludes `mls_send_hwm` (`gh-store-marmot.c` `MLS_STATE_SCOPE`).
- **Per-group inner-event dedupe** (`messages.c`): domain-separated SHA-256 over the group id and inner id. The legacy bare-id marker is still honoured, so nothing delivered before the upgrade comes again. Consequence (accepted): an event delivered before the upgrade in group A stays suppressed in group B.
- **Welcome leaf validation** (`mls_group_validate_imported_leaves`): runs the full §7.3 check for each leaf's own source. Using the leaf as its own predecessor only affects the identity comparison, which is correct. Key-package lifetimes are deliberately not enforced.
- **Group record v2:** the nostrdb serializer uses an exact-length check for v1 and v2. The SQLite `ALTER TABLE` is idempotent through `PRAGMA table_info`. Groundhog's schema v15 adds the snapshot column `c13` with a backfill. The only cost is that downgrading is impossible, because older readers reject version 2.

## Recommendations (in order)

1. **M1:** honour `wproc` for legacy Welcome records, or migrate them, before shipping the nostrdb backend to existing users.
2. **M2:** replace the capped candidate list with a "newer version exists?" probe (limit 1), and never fail the whole iterator on overflow.
3. **m5:** stop holding `sub_mutex` across the blocking enqueue.
4. **m1, m4:** fix the backoff reset rule and attribute each deferred Commit to its own committer.
5. **m2, m3, m6, m7:** spec alignment, error surfacing, test-hook hygiene and performance follow-ups.
