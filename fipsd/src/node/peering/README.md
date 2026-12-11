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

The handshake handlers (`node/handlers/handshake.c`, `peer/machine.c`;
owned by the dataplane/settle owner) still run their own configured-peer
retry with a fixed policy {5 s, 300 s, handshake timeout, 5}. Bead
nostrc-qtpj9.8 records the exact cutover that remains:

- replace `fipsd_peer_retry_*` with these reflexes on the dispatcher;
- count failures via `note_dial_failure`;
- run the retry slot from the dispatcher poll;
- run the floor via the startup connect;
- route the overlay enqueue from the nostr driver through a handlers command;
- take the gate from the published node status;
- take the policy from `node.retry.*` and per-peer `auto_reconnect`.
