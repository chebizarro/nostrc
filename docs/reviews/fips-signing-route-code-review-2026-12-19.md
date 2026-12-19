# FIPS signing route: code review

Date: 2026-12-19. Diff: `master...feat/fips-signing-route` (`e56af6891...0aa386964`). Contract: `docs/plans/fips-signing-route-2026-12-18.md` §§4.1–4.8; notes: `docs/plans/fips-signing-route-w0-findings.md`. Report only: no source changed, nothing built or run except one stand-alone Jansson measurement (F1).

## Summary

I found no memory-safety defect in the WebSocket codec or the door parsers, and no path where a mesh identity or a connection's proof gives signing rights. Replay admission is shared across the two routes in both hosts. Grotto does not confirm a pairing without a delivery callback. The lwIP change does not let one listener shadow another.

The confirmed problems are about resources and delivery evidence, all reachable by unauthenticated mesh peers:

- Unauthenticated peers can use far more memory than §4.8 allows (F1).
- One peer can stop every paired client from signing (F2).
- Proof can be borrowed by replaying someone else's signed event (F3).

There are three lower-severity issues besides (F4–F6).

| # | Severity | Area | One line |
|---|---|---|---|
| F1 | Medium | `door_server.c:478` | JSON parse before any token makes a 512 KiB frame cost about 10 MiB |
| F2 | Medium | `door_server.c:395-408, 437-442` | One unproven connection can drain the shared token bucket that paired clients need |
| F3 | Medium | `door_server.c:458-461, 709-718` | Proof (and PAIRED status if a relay is raced) can be earned with a replayed third-party event |
| F4 | Low | `door_server.c:796-812, 625-629` | Reserved slots can be held for 10 s by silent connections |
| F5 | Low | `door_server.c:625-629, 713` | Connection is dropped right after a slow pairing ack, losing the client's next request |
| F6 | Low | `signet/src/nip46_server.c:1189` | Signet classifies deny-listed bound clients as PAIRED |

## Confirmed defects

### F1 (Medium): pre-authentication JSON expansion breaks the §4.8 memory bound

**Where:** `nips/nip46/src/fips/door_server.c:476-478` (`message()` calls `door_parse` → `json_loadb`). The inbound cap is 512 KiB (`door.h:9`, `door_server.c:649`).

**What happens:** every complete text message is parsed into a full Jansson DOM before any check of verb, kind, token or proof. I measured Jansson (Homebrew build, macOS) on a 512 KiB frame:

- `[0,0,…]` (262,141 elements) raised max RSS by about **10.7 MB**.
- `["","",…]` raised it by about **10.0 MB**.

That is roughly a 20× expansion.

**Failure scenario:**

1. A peer opens 4 connections (the per-peer cap) and sends 512 KiB arrays back to back. Each one gets a `NOTICE` and is followed at once by the next.
2. With 9 mesh identities, all 36 connections do the same.
3. Peak transient memory is about 370 MB. §4.8 promises about 18 MiB (connections × inbound cap) plus held replies.
4. No token is spent and nothing needs to be proven. Each connection runs for 10 s, then the peer reconnects.

On small Signet hosts or phones this can be an OOM. Peer ACLs mitigate it only where deployed.

**Fix direction:** bound the structure before building a DOM. Either:

- run a linear pre-scan that counts tokens outside strings and rejects more than a small number (a NIP-01 message has a handful of top-level elements, and an event has at most about a hundred tags), or
- enforce a much smaller cap for non-`EVENT` verbs and for unproven connections, and/or
- limit concurrent parses per listener with a semaphore.

### F2 (Medium): the listener-wide token bucket lets one unauthenticated connection stop paired clients signing

**Where:** `take_token` (`door_server.c:395-408`), called from `request()` at `:437-442` before signature verification.

**Failure scenario:**

1. One mesh peer sends `["EVENT",{kind:24133, created_at:now, id:<64 hex>, sig:<junk>}]` at more than 16/s.
2. Each frame passes the kind and skew checks and takes a token, then fails verification. Failed verifications don't count as in-flight requests, so the per-connection inflight cap of 8 never applies.
3. The bucket stays empty, so every paired client's `EVENT` gets `OK false "rate-limited: …"`. The `fips-signer-kit` client skips `OK` frames, so each RPC simply times out after 60 s.
4. The attacker reconnects every 10 s to reset the prove deadline.

The 4 reserved slots (§4.8) let a paired client *reconnect* through a flood, but it still cannot *sign*.

**Fix direction:**

- Give each connection or peer a sub-bucket and charge failed verifications to that peer.
- Give connections with `c->paired` a separate share that unproven connections cannot drain.

### F3 (Medium; design level, behaviour confirmed): proof by replaying a third party's event

**Where:**

- `request()` records proof for **any** verified, fresh, first-seen kind 24133 event, before the host is consulted and whatever its `p` tag says (`door_server.c:458-461`).
- `matching()` sends replies to every proved connection (`:119-130`).
- The first completed write marks the sink accepted (`:709-718`).

**Failure scenario (a), no race needed:**

1. Client C talks over public relays (to this signer or any other).
2. Within 120 s, an attacker copies one of C's kind 24133 events and submits it to the door. The door has not seen that id, so it answers `OK true` and records proof of C.
3. The attacker's connection now receives a copy of every FIPS reply to C. They are ciphertext, so there is no loss of confidentiality, but C's activity becomes visible and linkable.
4. The attacker's completed write also counts as delivery. If C's own connection dropped during a Grotto approval, the held connect ack is written to the attacker. `stream_reply_done` then reports `accepted=1`, and `ack_on_owner` confirms the pairing that C never saw. C retries with the spent token and gets `invalid_pairing_token` (W0 §6).

**Failure scenario (b), relay operator races:**

1. A relay operator holds back C's request from the signer and submits it to the door first.
2. The host runs it on the FIPS route and classifies the attacker's connection PAIRED. That connection is then exempt from the prove deadline and eviction, and keeps a reserved slot.
3. The reply goes only to the attacker. The relay copy that arrives later is refused as a cross-route replay (Grotto `bunker_service.c:496-497`; Signet replay cache), so C never gets an answer.

**What still holds:** the event author stays the principal, so no signing rights are gained. This matches Meshign, but it weakens the "delivered" evidence that §4.6 relies on.

**Fix direction:**

- Record proof only after the host returns something other than `NOT_FOR_US`.
- Treat a write as delivery evidence only on a connection whose proving event the host admitted as first-seen.
- Consider dropping the stream reply when the host later sees the same event on the relay route.

### F4 (Low): reserved slots can be held without proving anything

**Where:** `door_admit_fd` gives a reserved slot at accept time (`door_server.c:796-812`). Reservation is enforced only when the first `EVENT` arrives (`:428`, `apply_admission` `:515`). `alive()` (`:625-629`) keeps a silent connection until `prove_ms` (10 s).

**Failure scenario:** while all 32 regular slots are busy or inside their 3 s grace, a flooder's newcomers take the 4 reserved slots. They upgrade (allowed up to 5 s) and send nothing, holding each slot for 10 s, again and again. That needs 9 mesh identities. A paired client that reconnects then competes for the single pending replacement. This contradicts §4.8: "can be held only by a connection whose first event proves a paired client".

**Fix direction:** give reserved connections a short deadline for their first event (for example `grace_ms`), and close them the moment a non-`EVENT` message arrives.

### F5 (Low): connection dropped right after a slow pairing ack

**Where:** the POLLOUT path calls `end_pairing` after the ack write (`door_server.c:713`). Then `alive()` (`:625-629`) fails once `born + 10 s` has passed, because `paired` is still false.

**Failure scenario:**

1. A Grotto approval takes more than 10 s.
2. The ack is written, and the worker exits on the next loop.
3. A request the client pipelined right after the ack may already have been read, its `OK` queued in `control`. It is dropped and its ingress cancelled (`:756-757`).
4. The client sees the socket close, which is a transport error for that call (§4.3: never re-sent).

**Fix direction:** after the reply to an UNPAIRED-classified request is written and accepted, renew the prove window (for example set `born = now`) so the next request can prove PAIRED.

### F6 (Low): Signet classifies suspended (deny-listed) bound clients as PAIRED

**Where:** `signet/src/nip46_server.c:1189` sets the classification from `bound == 0` (the binding lookup at `:661`), whatever the deny-list or policy outcome at `:851-857`.

**Failure scenario:** a deny-listed agent keeps a door connection forever and can keep a reserved slot, while every request it makes is refused.

**Fix direction:** classify PAIRED only when the decision passed the deny-list check. Otherwise use REPLY_ONLY.

## Concerns I could not confirm

- **U1. Deferred requests the wrapper drops.** If `deliver()` (`nostr-gobject/src/nostr_nip46_bunker.c:92-98`) skips a request because its generation is stale, nothing completes it. The door `Request` then stays linked for `request_ms` (300 s), using in-flight and `outstanding` budget. Every generation bump I found comes with a listener stop, so this is probably harmless; I did not exhaustively check other bump sites.
- **U2. Identity oracle through replies.** The door's `OK true` hides which identities the signer holds, but Signet answers an unbound client with an encrypted denial and sends nothing for a foreign `p`. So a reply arriving at all reveals which identity the node serves. The relay route leaks the same; noted, not a regression.
- **U3. Signet decision mutex.** `nip46_server.c:655` serializes relay and FIPS ingress across the whole decision, including SQLite and custody. I found no blocking user-presence step in `signet/src/fido.c`, but heavy SQLite contention will now stall relay ingress too. This is per plan; I did not measure it.
- **U4. lwIP reuse.** The overlap check in `do_listen` (`fipsd/src/ustack/stack.c:1000-1012`) only walks `st->listeners`. Today only listeners set `SOF_REUSEADDR`, and accepted connections inherit it, so lwIP still refuses a non-reuse PCB that collides with a listener. Any future path that sets reuse elsewhere would bypass this guard.

## Checked and found sound

- **Codec (`ws_parse.c`, `ws_codec.c`):**
  - Extended lengths: 64-bit high bit rejected, minimal encoding enforced, `n > cap - total` checked before the cast.
  - Masking: required server-side, forbidden client-side, applied per frame from offset 0.
  - Control frames: FIN, at most 125 bytes, own buffer, interleaving inside fragmented messages preserved. Opcode and continuation rules, reserved bits, UTF-8 (overlongs and surrogates rejected), close codes.
  - HTTP: the peek-then-consume reader never takes frame bytes; there is an 8 KiB cap and a 5 s deadline, also enforced under drip-fed input; `Content-Length`/`Transfer-Encoding` are refused; exact request line; Sec-WebSocket-Key padding is canonical.
  - Spans are never empty; `try_recv` yields after 32 reads; endless empty fragments cost CPU only until the prove deadline.
- **`door_json.h`:** NUL-embedded strings rejected, sub id at most 64 bytes, `since` non-negative.
- **Reply framing:** the `prepare_reply` buffer arithmetic is exact. The worst-case escaped sub id plus `DOOR_EVENT_MAX` gives 131,069 bytes, under 131,072.
- **Reply sinks (`nip46_envelope.c`):** the sink mutex is a leaf. No callback runs under the guard, `bunker_mutex` or the sink mutex. `deliver`'s ownership rules match W1. `complete_full` refuses after cancellation without taking notify data.
- **Door lifecycle:**
  - `stop` fences, joins accept, waits for workers, retires and settles outside the guard, then nulls `guard->server`. Sinks that outlive the server see `!s` in `enqueue` and `cancel_request`.
  - The `pending` counter is not decremented twice: connection exit clears `q->source`.
  - Only the owning worker closes its fd.
- **Grotto:**
  - Every early `REJECT` classifies REPLY_ONLY. UNPAIRED is reachable only with a live offer token or `allowed_pubkeys`, both bounded by the offer deadline.
  - Cross-route replay of the same event id is refused (`:496-497`), and same-route duplicates coalesce without running again.
  - A cached `connect` completes without notify, so it cannot confirm.
  - `grotto_bunker_fips_stop` drains the listener before the wrapper session is released (`bunker_service.c:788`, `:799-802`). `main_daemon.c` stops on name loss and in the main-context signal path.
- **Signet:**
  - Both routes enter one handler and one replay cache.
  - Lock order is decision → `ks->mu` → SQLite. Reply and CAS-audit handoff happen outside the lock, and the logout fence is kept.
  - `bunker_uri_locked` callers hold `ks->mu`; provision re-locks after unlocking at `key_store.c:639`, so there is no self-deadlock.
- **Secret handling:**
  - Both key loaders check: `O_NOFOLLOW`, regular file, effective-UID owner, no group/other bits, at most 4 KiB, final LF/CRLF only.
  - Buffers are wiped. The Signet mesh key must differ from the bunker key.
  - Logs show only 8-character npub prefixes, and library diagnostic text is withheld.
  - `issue_bunker_uri_with_fips` re-parses its output and wipes it on mismatch.
- **Relay route regression:** splitting the publish path keeps relay behaviour. NIP-04 modes stay relay-only, and NIP-44 v2 is pinned for streams. A relay reply over 65,535 bytes still produces no reply, as before.

## Coverage

**Read thoroughly:**

- `ws_parse.c`, `ws_codec.c`, `door_json.h`, `door.c`, `door_server.c`
- `nip46_envelope.c` (sink)
- the bunker-side hunks of `nip46_session.c` (ingest, deferred dispatch, stream reply, completion)
- `apps/grotto/src/bunker_fips.c` and the `bunker_service.c` / `main_daemon.c` diffs
- the Signet `nip46_server.c`, `signetd_main.c`, `key_store.c` and `relay_pool.c` diffs
- the lwIP diff and its lwIP bind/listen interaction

**Sampled:**

- `door_client.c` (first 200 lines)
- the FIPS link parser in `nip46_uri.c` (one pass)
- the wrapper's `request_cb` / `deliver`

**Not reviewed:**

- the client-exchange hunks of `nip46_session.c`
- tests, the fuzz harness, build files and docs
- Signet handler code outside the diff (I relied on the W0 lock-order notes)
