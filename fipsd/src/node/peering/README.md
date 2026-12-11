# node/peering — peering reconciler (nostrc-qtpj9.8)

Mirrors upstream jmcorgan/fips 6e44e88b7f89cceea36f8c02e9b4d1baa1882801
`crates/fips/src/node/peering/{reconcile,retry,vet,driver}.rs`.

`peering.{h,c}` is the sans-IO core. It reads no clock and does no I/O.
Time, the live peer/link view, the budget and the candidate pools come in as
inputs. Dials and retry schedules go out as actions in caller storage, and a
full action list counts its drops. The caller owns the retry-entry storage,
so the core allocates nothing.

## Layers (`fipsd_peering_reconcile`, priority order)

1. **Mandatory floor.** The auto-connect peers that are not connected,
   connecting or barred. Runs only when `policy.floor` is set (the startup
   peer-connect seam). Not budget-gated.
2. **Retry dial.** Drops expired entries, then refuses to grow when
   admission is closed. Dials at most 16 due entries per tick. Each dialled
   entry is held for the handshake window so the next tick cannot re-fire
   it. A connected peer's entry is consumed; a barred peer's entry waits,
   uncounted.
3. **Overlay pool.** Nostr open discovery enqueues due-now `OPEN_ADVERT`
   entries that expire at advert TTL × 2. The budget is
   `min(open_max_pending - pending open, handshake slots, peer slots)`.
   This is two-phase: the overlay never dials in its own call, so a later
   retry slot does. A configured author's pending retry is expedited and then
   skipped. Every skip reason is tallied (`fipsd_peering_tally`).
4. **Opportunistic growth.** Transport-neighbour claims and held LAN
   candidates, bounded by the discovery budget (16/tick), admission, the
   per-peer path cap (4) and the LAN in-flight cap (8). Configured LAN peers
   bypass the in-flight cap. At the peer limit, only claims refreshing a
   connected peer are dialled.
5. **Ceiling.** Enforced inline through the budget. Nothing is ever shed.

The gate comes from the published node state. READY/DEGRADED reconcile.
DRAINING suspends: the retry slot clears the schedule (the drain's
EMPTY_PEERING) and every reflex is a no-op. Any other state is inert.

## Reflexes

- `on_handshake_timeout` counts one failed round. The count is monotonic,
  saturates at `UINT32_MAX`, and the backoff is
  `fips_fmp_backoff_ms(count, base, cap)`. A non-reconnect entry past
  `max_retries` is dropped.
- `on_link_dead` keeps an existing entry's accumulated count (it never
  resets). A fresh entry starts at 0.
- `on_barred` keeps a configured auto-reconnect entry due the moment the bar
  ends.

Once-per-round loss (`fipsd_peering_note_dial_failure`): a round dials up to
4 paths, and a failed leg counts only when no other outbound leg or pending
connect toward the peer remains.

## Vetting and provenance

`fipsd_peering_unroutable_ip` is upstream `is_unroutable_direct_advert_ip`.
Mapped, compatible, translated and NAT64 IPv6 forms are judged by the IPv4
address they carry. Both paths use it:

- Nostr ingest (`nostr/advert.c` `public_ip`).
- The dial-time vet (`fipsd_nostr_node_driver_admits`). A configured or
  tracked author's advert is `HELD` and dialled as given. An open-discovery
  author's UDP/TCP endpoints are dialled only at an admitted IP literal.

Divergence: C refuses a host name in an open advert instead of resolving it
for up to 250 ms on the rendezvous thread.

The ACL and the Nostr protections are unchanged. The ACL still gates every
handshake in `node/handlers`, and the nostr runtime keeps its event-driven
REQ/EOSE catch-up, cooldown and per-id dedupe.

## Wiring status

The dispatcher drives this core from `node/handlers/peering.c` (upstream
`peering/driver.rs`):

- the retry slot runs `fipsd_peering_reconcile` from the legs poll, and its
  CONNECT actions dial on the ordinary path: a HELD entry at its configured
  address, an OPEN_ADVERT entry at its cached advert's first endpoint;
- the floor runs only from the startup peer-connect
  (`fipsd_node_handlers_dial_configured`);
- a failed dial round goes through `note_dial_failure` over the live legs;
- a removal applies upstream's Reconnect row by its settle `why`: dead,
  orphaned, disconnected or replaced is `on_link_dead`; admin is
  `fipsd_peering_forget`. A promotion forgets the entry;
- the nostr driver hands an open-discovery author's vetted endpoints to a
  handlers command (`fipsd_node_handlers_overlay_advert`). That command runs
  `fipsd_peering_reconcile_overlay`, and a later retry slot dials. A held
  author is still dialled as given. The outcome goes back to the rendezvous
  runtime, and only an accepted advert is marked delivered there. A refusal
  for budget, or one that arrives before the node runs, arms a re-offer.
  The first dispatcher pass that finds the node running with overlay room
  asks the runtime to offer undelivered adverts again, up to that room.
  An EOSE catch-up delivery is the startup sweep and is held to
  `startup_sweep_max_age_secs`;
- the gate is read from the published node status, and a change re-arms
  the dispatcher's deadline cache. DRAINING clears the schedule on the next
  pass and stops transport discovery dials;
- the policy comes from `node.retry.*`, per-peer `auto_reconnect`, nostr
  `open_discovery_max_pending` (stored up to 1024) and the advert TTL × 2.
  The budget comes from `node.limits` against the peer and leg tables.
- a redial-loop bar (handshake.c `bar_redial`) re-seeds a configured
  auto-reconnect peer through `on_barred` after its admin removal forgot the
  entry; the entry's wake waits for the bar's end, and `fipsctl acl unbar`
  makes it due at once.

Open: the opportunistic layer's pools are empty. Transport-beacon and LAN
dials keep their own paths in `node/handlers` and `mdns`.
