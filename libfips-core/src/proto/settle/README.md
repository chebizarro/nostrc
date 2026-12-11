# Settlement core

Source: `crates/fips-core/src/proto/settle/` in jmcorgan/fips at
`6e44e88b7f89cceea36f8c02e9b4d1baa1882801`.

This directory ports **params, links, legs, gates, table arbitration and join**.
Public headers are `fips/proto/settle.h` and, under `fips/proto/settle/`, `gates.h`,
`input.h`, `output.h`, `table.h` and `join.h`. The independent test-only history/judge
is under `model/`; it uses no production settlement types or algorithms. Test mapping and qualification:
[`tests/SETTLE.md`](../../../tests/SETTLE.md).

- `params.c`: upstream defaults, binary64 backoff/truncation; bounded deadlines
  reuse the shared `fips/host.h` instant operations and `fips_deadline`.
- `links.c`: bounded records/paths, derived-index queries, attribution, capability,
  path migration, shared-connection release and retirement. Queries derive the
  index from records instead of maintaining a second owning collection.
- `legs.c`: dial/answer records, byte-identical resends, failed-send retry,
  retained answers, deadlines, ordered poll/close, and explicit index-lease moves.

The caller supplies storage, time and synchronization. No allocator, clock read,
IO or global mutable state is used by the production core. Storage and arguments/outputs must not alias;
initialized owning collections must be drained before reinitialization. Owning
leg/lease values must not be copied or modified by callers. Supplied durations
must be normalized (`nanos < 1000000000`) and instants must share a compatible
host clock. Poll returns borrowed resend bytes until the next mutation; the host
reports send success/failure explicitly. Reaped outputs return owning leases.

C-local limits are caller-selected record/path capacities, transport address
capacity and a 4096-byte transcript bound. Capacity/ID/transcript rejection is
transactional. Poll conservatively preflights `1 + path_count` close slots per
reaped link; this can exceed the number of actual deduplicated closes.

- `gates.c`: all six restart sources, floors, replay/silent/redial memory,
  dampener stamps, refused counts and identity expiry. Caller-selected identity
  capacity and 64-entry per-identity ephemeral bounds fail transactionally.

- `table.c`: admitted-msg1/answer protocol, connecting/dial lifecycle, crossing
  tie-break, redial slots and proof-driven swaps, caps, ordered effects, path
  attribution/moves, restart/removal and connection keep rules. Two disjoint
  caller-owned arenas checkpoint fallible operations and swap only after success.
  Infallible per-frame `Heard` reports update directly without copying arenas. A failure preserves
  the live state, previous output list and input lease. Table outputs copy byte
  payloads; Install/Free leases must be consumed before another mutation.
  A held peer's changed-epoch msg1, a redial and a StageReplace keep the
  incumbent through Ask/Hello/Sent; only the candidate's LegHeard swaps it.

- **C-local executor extensions** (not upstream; no oracle vector names them,
  so parity with the oracle-compared core is unaffected). Upstream's same-epoch
  `Replace` removes the incumbent before its Ask (`Table::admit`); C keeps that
  for parity and adds `FIPS_SETTLE_IN_STAGE_REPLACE`, the proof-required form
  that holds the candidate beside the incumbent as a leg and swaps (cause
  Replacement) only at its LegHeard. `fips_settle_table_stage` /
  `staged_outputs` / `staged_held` / `commit` / `abort` let the host inspect a
  plan before publishing it, and refuse it with the live table, prior outputs
  and input lease unchanged. The contract is in `table.h`; tests are in
  `tests/test_settle_contract.c`.
  The H1 memory (`fips_settle_retirements`, refusals `RETIRED`/`COOLING`)
  is the second extension: a bounded (64-entry, oldest-overwritten,
  never-refusing) arena-resident ring of epochs a held peer was proven to
  have left and of reaped unproven candidates' msg1 ephemerals (one more
  handshake window). A held peer's Msg1 matching it is refused before
  classification; it commits/aborts with the arena. Contract in `table.h`.

- `model/`: independent abstract history, judgment and query APIs; 72 upstream
  model test cases plus 13 gate/model histories are replayed in C. Only compiled
  with `FIPS_TEST_HOOKS`; the default library contains no model implementation.

- `join.c`: start/shift/stop of real rekey and path slots, ordered rekey routing,
  eagerly snapshotted path/core mirrors and roam/bind reports. A caller-owned
  iterator borrows output owners without copying leases, keys or driver slots.
  Start refuses a foreign authenticated key transactionally. Shift preserves a
  foreign-key machine and returns the unused setup lease; accepted shifts carry
  replay/link-age state before renewing paths. Clear only after host effects.

- `parity.c` (test-only): all 46 shared schedule descriptors, transport/mode
  defaults, typed marks/lines/core overrides, transactional trace reader/formatter,
  and missing/duplicate/mismatched script scans. The fixed bounds and ASCII text
  domain are documented in `parity.h`. Generated data is checked against Rust.
  Reading the committed trace is not a claim of executing a node/world schedule.

- `faults.c` (test-only): all 181 source names, 128 applicable core mutation
  sites (plus 10 C-local H1-memory mutation sites), caller-owned thread scopes and fail-closed selection. Production macros
  are literal false. The registered mutation test kills every enabled mutation
  only after unmutated controls pass; unsupported harness/candidate guards are
  inventoried rather than exposed as no-op switches. C derives its index, so the
  cached-index staleness mutation is structurally inapplicable. See
  `tests/SETTLE-FAULTS.md` for every source site and boundary.

Not yet ported: alternative candidate policies and the world/joint/legacy
simulators. C-local bounded explorers (`tests/explore_settle.c`) qualify the
gates beside the model and the shell-driven table; see `tests/SETTLE.md`.
Test-only Rust replant/naming/drive helpers are not exposed. The production
shell adapters `reap_leg`, `open_link`, `drop_leg`, `unadopt` and refused-count
writers are provided. The test-only helpers/explorers are **not** claimed as covered simply because
the production table and independent model have differential tests. Remaining
world/explorer qualification is tracked in `nostrc-f12v2.8`; the production
settlement modules and independent history/judge are implemented.
No fipsd node/peer wiring is included.

`upstream/` contains byte-for-byte snapshots of the upstream README and three
spec files at the pin above. They describe the **whole upstream implementation**,
not a claim that those rules are implemented here. Upstream source and specs
remain authoritative. C-local resource/text bounds and the unported simulator
boundary above are explicit; runtime differential tests are not a node-convergence
or live-compatibility claim.
