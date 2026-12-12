# Settlement test mapping: core port, explorers and simulator boundary

The legacy FMP establish, resend/timeout, pending-connection, promotion and
silent-session decisions retired in nostrc-qtpj9.14 are tested here through
settlement's model, gates and table rather than the old FMP decision APIs.
FMP framing, ingress and rekey retain separate tests and differential vectors.

Source: `crates/fips-core/src/proto/settle/` at
`6e44e88b7f89cceea36f8c02e9b4d1baa1882801` (wave 27; previously
`64f5b4d482cfe14abad108ffc2d92128f7658311`).

## Scope

Implemented: params, link records/paths/derived index/attribution/close rule,
handshake legs/answers/resends/deadlines/lease ownership, restart gates
(including the split-redial loop trip, alternating-transport trigger and the
bar), input/output vocabulary, production table arbitration, the production
join adapter, the independent model history/judge, test-only parity
vocabulary/schedules/trace machinery, the 181-name fault catalog with 128
applicable core guard mutations (plus 10 C-local H1-memory mutations), bounded C explorers (`FipsSettleExplore`),
C source fences (`FipsSettleStructure`) and the world replay
(`FipsDiffSettleWorld*`, below): upstream's world, joint, legacy and
simulation harnesses run unmodified at the pin as the oracle, and C replays
every core table operation and every distinct model transition they make.
Those harnesses are not translated to C, and upstream's alternative candidate
policies are not implemented; see the boundaries below. No fipsd integration
(qtpj9, Q), hosted CI, live networking or full settlement convergence is
claimed. `nostrc-f12v2.8` tracks the qualification. Pinned upstream specs are in
`src/proto/settle/upstream/`, verbatim, and are not a claim that every upstream
rule is implemented in this subset.

The complete inventory below lists **422 Rust test functions in 36 files** at
the pin, including feature-gated slow tests: **333 ported, 25 covered-by,
64 not ported** (49 HARNESS, 10 LEGACY, 2 MUTATION, 1 STRUCTURE, 1 IGNORED
and the 181-name meta-sweep). Wave 27 ended at 262 ported, 25 covered-by
and 135 not ported. The world replay ported 31 of the 56 WORLD rows, 37 of
the 64 JOINT rows and 3 of the 11 LEGACY rows; the joint rows replay the settlement core only (see
the world replay section). Covered-by is a many-to-many behavioral mapping, not
a claim that every original assertion/helper was translated. Attribute-line
numbers identify the pinned sources. The raw count excludes the string literal
`"#[test]"` in `tests/mod.rs`'s own scanner.

### C-local executor extensions (not upstream)

Upstream's same-epoch `Replace` removes the incumbent before its Ask
(`Table::admit` calls `remove(peer, Why::Replacement)` first). C keeps that
order for parity, and the oracle-compared vectors exercise only upstream
inputs. For the node executor (nostrc-qtpj9.1/.2) C adds:

- `FIPS_SETTLE_IN_STAGE_REPLACE`, the proof-required Replace: the same cap,
  full, slot and gate floors (source Replacement), but the candidate is a leg
  beside the incumbent, and only its LegHeard swaps it in, with cause
  Replacement. Abandon, Unsendable or the deadline retire only the candidate.
- `fips_settle_table_stage`/`staged_outputs`/`staged_held`/`commit`/`abort`:
  a precommit plan the host can inspect and refuse, with the live table, prior
  outputs and input lease unchanged. While a plan is staged, other mutations
  return `FIPS_ERR_RANGE`.
- The H1 memory (nostrc-qtpj9.12), which upstream has no equivalent of: a
  bounded, arena-resident ring of (a) epochs a held peer was proven to have
  left (a committed LegHeard or own Msg2 that changes the held epoch) and (b)
  msg1 ephemerals of unproven candidates reaped at their handshake deadline,
  each for exactly one more handshake window (not for Abandon, Unsendable,
  supersession or close). A held peer's Msg1 matching either is refused
  (Reject, Gate `RETIRED`/`COOLING`, no source) before classification,
  independently of the gates' heard/silent/replay memory. 64 entries
  table-wide, oldest overwritten first, never a capacity refusal; it commits,
  stages and aborts with the arena. This replaced fipsd's host-side
  `FIPSD_RESTART_HISTORY` ring.

Changed-epoch restarts and redials already keep the incumbent until the
candidate's proof at this pin, as upstream does. The contract is in `table.h`;
`test_settle_contract.c` covers Q's negative test (Dial/Msg2 incumbent,
drained, a new-epoch Msg1 at 16 s on another pair: Ask with the same held link
and no Remove), denial by Abandon/Unsendable/expiry, late proofs, Replace
parity, StageReplace floors, and stage/abort/commit ownership, and the H1
memory: retirement by proof and by own Msg2, refusal before Ask, the live
epoch and other identities untouched, survival of a first frame and an
identity lapse, the held-only rule, the 64-entry bound and oldest-first
eviction, the exact cooldown window, no cooldown on denial/abandonment/own
dials, and stage/abort/commit/failed-step atomicity.
`diff/settle.c` refuses StageReplace in a vector by construction, and a vector
whose run produces a `RETIRED`/`COOLING` Reject; `FipsSettleStructure`'s
`extensions` fence keeps both refusals and the C-local header comments.

## C coverage

`FipsCoreSettleTest` runs 40 same-named adapted upstream gate tests in
`test_settle_gates.c` (all of `tests/gates.rs` except the model-beside history
replay and the defaults check, which are covered elsewhere), plus
transactional arena/parameter rejection checks. `test_settle_model.c` checks
the independent defaults against the gate intervals, model arena limits,
transactional failure, clock overflow and batch runs. `test_settle.c` adds
capacity preflight/output sentinels, full arenas, ID exhaustion, oversized
transcripts, replacement/take lease moves, failed sends, a zero resend cap,
quiet/resend accounting, transport-based `link_on`, a short host clock, and
slot reuse followed by ascending close/lease output. Four pthreads run
**independent** caller-owned states; shared-object mutation requires caller
synchronization. `test_settle_table.c` checks post-partial-write arena
rollback, input lease preservation, connecting facts overriding dial facts,
unconsumed-output ownership barriers, idempotent close, and the 7 upstream
hold/move-answer tests through the `FIPS_TEST_HOOKS` adapters.
`test_settle_contract.c` is the executor contract above.

`FipsDiffSettle` (`diff/settle.c`, `vectors/settle.json`, the `fips-diff`
row) checks **225 traces and 4125 rows** exported by the registered
`tools/fips-vectors/src/settle.rs`, which runs unmodified upstream `fips-core`
at the exact pin, not a C-derived oracle:

- 192 deterministic mixed link operations, with every record, index, placement
  and close snapshot;
- 11 leg traces varying the multiplier, resend interval, origin cap, answer
  and failed-send retry;
- a 148-row gate trace across all six sources, both floors, stamps,
  replay/silent/redial memory, partial forgetting, refusal counts, identity
  lapse and split clocks;
- 125 table traces running every original `tests/table.rs` assertion body
  against pinned upstream, recording every input, ordered output and public
  state view;
- 72 model traces preserving every original `model/tests/` body, with
  judgments and complete public model state compared after each event;
- 13 gate/model histories pairing production C gates with the independent C
  judge;
- 76 join routing rows;
- 791 parity rows over all 46 shared schedules.

Ephemerals are opaque IDs, mapped injectively on each side of the gate trace.
The replay rejects a wrong pin, family, schema or trace count, and mismatched
outputs. The exporter rejects mutation environment switches. Exporter
adaptations are imports and test registration, observing (not changing) digest
construction, one private gate-writer fixture, and removing candidate-only
output arms absent from the dependency's `test-hooks` build. The model shares
no production table/gate/rekey algorithm or state. Its copyable arenas and
histories are bounded to 128 entries, and capacity/clock failures leave state
and outputs unchanged. As upstream does, model APIs require `FIPS_TEST_HOOKS`,
and the default library archive contains none of it.

Join adds native tests of real IK start/stop, refused foreign-key shifts,
carry/renewal, lease returns and both option-slot flags.
`test_settle_composed.c` drives table outputs through real C join, rekey and
path slots in both multipath modes. Rekey/path sources are compiled directly
into the test executables for TSan. This is C-local lifecycle qualification. Upstream's one-node `Drive` and
its named comparison histories (`tests/cmp.rs`) are world-replayed.

Parity checks parser/round-trip/core-override rows, all 46 immutable shared
schedules, the unshared-start explanations and derived rekey/path settings.
All four original parity assertion bodies run in the exporter, with C
adaptations in `test_settle_parity.c`. C-local text is NUL-free ASCII, and its
bounds are documented in `parity.h`. `tests/tools/generate_settle_parity.py
--check` detects drift from the pinned Rust oracle. Reading the trace is not
evidence that either side executed those schedules.

The `FipsSettleFaults` sweep is four CTest entries,
`FipsSettleFaultsShard1of4`–`4of4`. Each checks the catalog and runs both
unmutated executables first, then takes catalog positions `i % 4`, so together
they sweep every mutant exactly once. Each shard requires an invariant assertion or golden mismatch for every enabled
mutation; crashes, sanitizer errors and unsupported/no-op names do not count
as kills. **All 128 implemented upstream mutations and the 10 C-local
H1-memory mutations are killed.** Production macros are
literal false, and the archive contains no fault, parity or model symbols.
`SETTLE-FAULTS.md` inventories all 181 upstream names and the C-local ones
(`settle_fault_origins.json` `c_local`, each required to have a C site): `IndexStale` is structurally
absent, because C derives its index; `AgedTieBreak` needs the alternative
candidate policy; 51 guard upstream's Rust oracle harness (world, joint,
legacy and comparison), which the capture script's meta-sweep runs at the pin.
Those refuse activation in C rather than being no-op toggles.

`FIPS_ENABLE_FUZZERS=ON` adds `fips_fuzz_settle`, with the core instrumented
with `-fsanitize=fuzzer-no-link`. The fuzzer drives bounded link/leg
operations (renewal, turn, quiet, resend) and all 31 table inputs plus
poll/close, checking lease conservation after every step, failure rollback and
owner draining. Join fuzzing builds each `fips_path_output` as a typed host
value. `FipsFuzzSettleRegression` replays the hosted-CI UBSan crash
`corpus/fips_fuzz_settle/crash-5b340d5e…` with `halt_on_error=1`; the
`every-input` seed reaches every input kind.

## World replay (`FipsDiffSettleWorld*`, `tests/tools/run_settle_world.py`)

Upstream's world, party, starts, drive, shadow, comparison, oracle, joint
and legacy harnesses (about 19,000 lines of Rust under `tests/`) are used as
the oracle rather than translated, as the table and model traces are.
`tools/fips-vectors/scripts/capture-settle-worlds.sh` applies the reviewed
test-only recorder
`tools/fips-vectors/upstream-patches/<pin>-settle-capture.patch` to a
disposable checkout at the pin. There it first runs upstream's guard
meta-sweep with the recorder off (181 rows, 2 rekey rows, 276 tests, each red
under its switch and green with none). Then it runs every test under
`proto::settle::tests` except the meta-sweep, twice, with the recorder on. It
requires every test to pass and the two runs to be byte-identical, and writes
`vectors/settle-world/settle-world.jsonl.gz`.

The recorder (`tests/capture.rs` in the patch) changes no behaviour:

- Defaulted `cfg(test)` hooks on the `Flow` trait, overridden only for `Ik`,
  observe `Table::new`, `step`, `poll`, `reap_leg` and `close`. A wrapper of
  `Judge::step`, and `Judge::new`, observe the reference model. It is off
  unless `FIPS_SETTLE_CAPTURE_DIR` is set, and stays off under
  `FIPS_SETTLE_FAULTS` or `FIPS_SETTLE_CANDIDATE`.
- The capture id it adds to `Table` compares equal and prints as nothing,
  so world digests and equality are unchanged. Every upstream test passes
  with the recorder on and with it off.
- Before each operation, the table's state is checked against the one
  recorded after its previous operation. A test that changed a table by
  another route (a planter) would be refused rather than replayed wrongly;
  none does. Tables running a candidate rule (`Table::under`) are excluded
  and counted.
- Each table operation records its input, its ordered outputs, and the first
  128 bits of the SHA-256 of its complete public state view, as compact
  sorted-key JSON. That view is the `FipsDiffSettle` table snapshot: records,
  index, held, legs, gates, redials and wake.
- The reference judge is a pure function of its public state (every field
  is in the snapshot). So each distinct transition is recorded once, as
  (pre-state, event) → (judgment, post-state digest), and so is each distinct
  judge built.

`fips_diff_settle --world` replays them:

- tables, in operation order, with each output compared in full and each
  state by digest;
- each judge built, by digest;
- each transition, loaded from its pre-state (the round trip is checked
  against the snapshot), stepped, and compared.

The C-local H1 memory is turned off for the replay by the
`FIPS_TEST_HOOKS`-only `fips_settle_table_test_upstream`, and any
`RETIRED`/`COOLING` Reject is still refused. With it on, exactly one history
differs: at row 27 of
`regress::a_replayed_msg1_that_promoted_an_unheard_peering_stays_refused`,
the replayed msg1 is refused before classification (`Reject`, no source,
Gate `RETIRED`), where upstream refuses it as a Restart at the heard floor.
That is the qtpj9.12 contract, not a divergence.

The fixture holds:

- 249,314 table operations in 124 table groups (a test's operations, cut where
  none of its tables is live);
- 93,437 distinct model transitions, from 8,281,677 model steps;
- 7 judge builds.

It is 5.5 MB gzipped. The runner checks the header (pin, family, generator,
counts). It splits table groups across six shards by weight and model
records by position, and requires `fips_diff_settle` to report exactly the
records it was sent. `FipsDiffSettleWorldSelfTest` requires nine planted
corruptions of a real slice to be refused: the pin, the family, a table
digest, table outputs, a short group, a judge digest, a transition digest,
transition outputs and a transition pre-state.

An open-loop replay is equivalent to running these worlds on the C core, up
to the public state view compared. The worlds are deterministic and reach
the core only through these operations and those reads, so identical outputs
and state at every step give identical inputs at the next. The worlds' own
transports, parties, oracle predicates, digests and shrinker are Rust test
machinery. Their tests are dispositioned HARNESS below: each passes at the
pin in the capture run, and the core and model histories it drives are
replayed. Under the joint harness, upstream's rekey and path machines run
over the test-only stub IK profile. C replays only the settlement core
there; its rekey and path machines are qualified by their own vectors
(`REKEY.md`, `PATH.md`).

## Explorers (`FipsSettleExplore`, `tests/explore_settle.c`)

These are C-local bounded explorers, written to qualify what the untranslated
Rust explorers cover at the core boundary (the world replay checks every table
operation those Rust explorers make). They are not translations of
`tests/explore.rs` or `tests/joint/explore.rs`.

- **Gates beside the model.** Every history up to depth 5 from 3 roots, plus
  2000 seeded walks of 48, over 15 event letters: restart and replacement
  questions from each source, resends, frames on the leg and the held session,
  waits of 1 ms, 999 ms and 14 s, own and rekey restarts, and redial swaps
  with split evidence. Production gates and the independent judge answer
  every question and must agree; stamps, the trip and the bar are checked.
  `fakes/settle_beside.h` implements the Beside rule. It prunes only events
  outside the model's vocabulary (counted, 0 at the arena bound).
  Default: 141294 histories and 2000 walks; 96679 questions (53005 accepted;
  unheard 6105, heard 37524, dampened 464), 2561 stamps, 0 disagreements.
- **Shell-driven table.** Every sequence up to depth 3 over 19 letters, plus
  400 seeded walks of 40 replayed twice. The letters are dials, msg1/msg2,
  replace/redial reads, connects, frames, heard reports, sends, polls,
  removals, admin/unbar and a full redial cycle. The world has 8 slots, two
  transports and identities on alternating pairs. The shell answers each Ask
  with Hello and each Answer with Sent, and classifies Rekey as Replace
  (unheard) or Redial (heard, off-link), as upstream's node does. After every
  step the explorer checks:
  - lease conservation;
  - failure transactionality;
  - the held↔link-holder bijection;
  - legs only on live links;
  - no barred peer held, and every barred msg1/connect refused BARRED;
  - determinism, by replaying the walk's digest.

  Default: 121926 steps, 13344 installs, 86 swaps, 854 bars, 5542 barred
  refusals, 0 invariant failures.

`--deep` raises the bounds (gates depth 6 and 20000 walks; table depth 4 and
4000 walks). The deep run is clean: 1254451 histories and 893733 questions with
0 disagreements; 1694630 table steps, including 112 capacity failures, each
checked for rollback, with 0 invariant failures.
`--replay` reruns a recorded walk; `--fault NAME` runs under one mutation. On
its own, the explorer kills 19 of the 128 mutations.

## Not-ported reasons

- **HARNESS**: the test checks upstream's Rust test machinery itself: the
  deterministic world and transports, an oracle predicate, the shadow
  comparison, an explorer's or the simulation's replay, digest or shrinker,
  the joint harness's stub names or machine composition, or a fence of the
  joint harness sources. C does not port that machinery; it runs upstream as
  the oracle of the world replay. Each such test passes at the pin in the
  capture run, its guards are killed by the meta-sweep the capture runs
  first, and any core or model history it drives is replayed.
- **LEGACY**: the test checks upstream's Rust model of the deployed `master`
  (or `maint`) node, a release C does not ship. Any reference-model steps
  beside it are replayed. The current-node legacy simulations, in which a
  joint node (the real core) meets upstream's model of `maint`, are ported by
  the world replay (`tests/legacy/maint.rs`). Deployed 0.5.x interop is
  qualified through upstream's proto/rekey legacy models, whose vectors C
  reuses (`FipsDiffRekeyLegacy`). No live compatibility or fipsd node-parity
  claim (qtpj9) is made.
- **IGNORED**: upstream `#[ignore]`s the test at the pin as a known defect of
  its own bundle model, so it runs nowhere upstream and has no oracle.
- **MUTATION**: the two alternative candidate-policy tests run upstream's
  `cfg(test)`-only candidate rules (`Table::under`), which neither upstream's
  production nor its test-hooks build contains; porting them would extend the
  frozen C API with non-production rules. Their production-rule table
  operations are replayed by the world shards; their candidate tables are
  counted and excluded. The 128 applicable runtime guard mutations are ported,
  with the complete fault inventory.
- **META**: the 181-name meta-sweep is run at the pin by
  `capture-settle-worlds.sh` before every capture (181 rows, 2 rekey rows, 276
  tests), so the Rust oracle harness the fixture comes from is itself
  qualified. Its 51 harness guards mutate that harness, not the core.
- **STRUCTURE**: `FipsSettleStructure` (`tests/tools/check_settle_structure.py
  --self-test`) is the C equivalent of upstream's source fences: file
  classification, the production archive list, the `FIPS_TEST_HOOKS` fence,
  core↔model include fences, no `default:` in core switches (C's
  wildcard-arm fence, with `-Wswitch`/`-Werror`), no setters, and no retired
  `RekeySide`. Nine planted violations must each be caught. The
  test-name↔guard listing scans upstream's Rust test names for the meta-sweep;
  it passes at the pin in the capture run, and C's catalog drift check is
  `generate_settle_faults.py --check`.

Infrastructure helpers without test attributes are not counted as tests.
Test-only replant/naming/drive helpers are not exposed. See the module README
for API bounds.

## Qualification commands

2026-12-11, wave 27 at `6e44e88b`. Each configuration ran `FipsCoreSettleTest`,
`FipsDiffSettle`, `FipsSettleFaults`, `FipsSettleExplore` and
`FipsSettleStructure`, with warnings as errors:

| Platform | ASan+UBSan | TSan | GCC 13 `-Werror` | Fuzz, UBSan `halt_on_error=1` |
|---|---|---|---|---|
| macOS arm64, Homebrew LLVM | 5/5; 128/128 killed | 5/5; 128/128 killed | n/a | 60 s, 70954 runs, clean |
| Ubuntu 24.04 arm64 VM, clang-18 | 5/5; 128/128 killed | 5/5; 128/128 killed | 5/5, 0 warnings | n/a |

Both replays check **225 traces / 4125 rows, zero skipped/failed**, against
fixture SHA-256
`7dea08c9638c5adeca76add2cb9818d35a4e5e9e857e12b2a2ccc5fbabdd2959`. Linux
builds held `/tmp/w27-build.lock` and used `-j4`. The mutation sweep runs up
to four mutant processes at once (`--jobs`, results in catalog order). One
120 s test was not enough on a hosted 3-core macOS TSan runner (119/128 done
at the limit, wave 27 staging run 48767895379), so the sweep is sharded into
four self-contained 120 s entries rather than given a longer limit.
Local macOS TSan: the unsharded sweep takes 32 s at `--jobs 3`; each shard (its
baselines included) takes 8–10 s at `--jobs 3` and 22 s serially.
Only explicit mutation children use `prctl(PR_SET_DUMPABLE, 0)`, so Apport
does not collect intentional aborts. The TSan test executables compile every
production settlement source directly, because global CMake leaves the core
archive uninstrumented under TSan. No suppression or sanitizer exclusion was
added. `scripts/check-unsequenced-args.py` and
`scripts/check-errno-after-park.py` (each with `--self-test`), both generator
`--check` runs and `git diff --check` pass.

```sh
# macOS: SRC=<worktree> CC=/opt/homebrew/opt/llvm/bin/clang, plus -DNOSTR_USE_SYSTEM_NSYNC=OFF.
# Linux VM: SRC=~/w27-settle/src, CC=clang-18 (or gcc-13 with no sanitizer flags).
cmake -S "$SRC" -B "$BUILD" -G Ninja -DCMAKE_C_COMPILER="$CC" \
  -DCMAKE_BUILD_TYPE=Debug -DGO_WARNINGS_AS_ERRORS=ON \
  -DBUILD_FIPS=ON -DBUILD_APPS=OFF -DBUILD_RELAYD=OFF \
  -DBUILD_LIBHANAMI=OFF -DBUILD_LIBMARMOT=OFF -DBUILD_MARMOT_GOBJECT=OFF \
  -DBUILD_NOSTR_GOBJECT=OFF -DBUILD_NOSTR_GTK=OFF -DSIGNET_ENABLE=OFF \
  -DWITH_NOSTRDB=OFF -DLIBNOSTR_WITH_NOSTRDB=OFF \
  -DGO_ENABLE_ASAN=ON -DGO_ENABLE_UBSAN=ON -DFIPS_ENABLE_FUZZERS=ON
# For TSan, replace the last three flags with -DGO_ENABLE_TSAN=ON.
# Linux: prefix every build with flock /tmp/w27-build.lock (the VM has 3 GB RAM).
cmake --build "$BUILD" --target fips_core_settle_test fips_diff_settle fips_settle_explore -j4
ctest --test-dir "$BUILD" --output-on-failure \
  -R '^(FipsCoreSettleTest|FipsDiffSettle|FipsSettleFaultsShard[0-9]+of[0-9]+|FipsSettleExplore|FipsSettleStructure)$'
"$BUILD/libfips-core/tests/fips_settle_explore" --deep

# Fuzz: ASan/UBSan build only, with the seeds copied into a scratch CORPUS.
cmake --build "$BUILD" --target fips_fuzz_settle -j4
UBSAN_OPTIONS=halt_on_error=1 "$BUILD/libfips-core/fuzz/fips_fuzz_settle" "$CORPUS" \
  -max_total_time=60 -max_len=4096
```

The world replay (wave 30) ran in the same configurations, as
`FipsDiffSettleWorldShard1of6`–`6of6` and `FipsDiffSettleWorldSelfTest`
(labels `fips-diff`). Its fixture was captured, and can be checked, with:

```sh
CARGO_HOME=~/.cargo "$SRC/tools/fips-vectors/scripts/capture-settle-worlds.sh" \
  /absolute/fips-checkout-holding-the-pin "$SCRATCH/settle-world.jsonl.gz"
cmp "$SRC/libfips-core/tests/vectors/settle-world/settle-world.jsonl.gz" "$SCRATCH/settle-world.jsonl.gz"
python3 -I "$SRC/libfips-core/tests/tools/run_settle_world.py" \
  --runner "$BUILD/libfips-core/tests/diff/fips_diff_settle" \
  --vectors "$SRC/libfips-core/tests/vectors/settle-world/settle-world.jsonl.gz" --shard 1/1
```

The vectors were regenerated by the registered exporter at the full-SHA pin,
with every unmodified upstream assertion body retained:

```sh
CARGO_BUILD_JOBS=4 cargo run --quiet --locked \
  --manifest-path "$SRC/tools/fips-vectors/Cargo.toml" \
  --target-dir "$SCRATCH/export" -- export --out "$SCRATCH/vectors"
cmp "$SRC/libfips-core/tests/vectors/settle.json" "$SCRATCH/vectors/settle.json"
python3 "$SRC/libfips-core/tests/tools/generate_settle_parity.py" --check
python3 "$SRC/libfips-core/tests/tools/generate_settle_faults.py" --check
```

The settle output is byte-equal, both with this branch's `Cargo.lock` and with
P's wave27/pin `tools/fips-vectors` (its lockfile and default `settle`
feature) overlaid with this branch's settle exporter. So after the merge,
`ctest -L fips-diff`'s `FipsDiffSettle` row replays the `6e44e88b` oracle
(`pin` in `settle.json`) instead of the `64f5b4d4` one. Negative checks reject
a wrong pin, family, schema or trace count, a corrupted model judgment and a
corrupted model state, as well as the forbidden mutation environment
variables. This item delivers only the settle vectors; P owns the other
families and the shared pin metadata.

### CI handoff (P owns the workflow)

`fips-ci.yml` builds `fips_core_settle_test` and `fips_diff_settle` in every
configuration and runs `-R '^Fips'`. That selects `FipsDiffSettle`,
the four `FipsSettleFaultsShard*` entries,
`FipsSettleExplore` and `FipsSettleStructure`; TSan's
`-E '^FipsCore'` keeps the last three, and its explicit `FipsCoreSettleTest`
run covers the first. `fips_settle_explore` is a build dependency of
`fips_core_settle_test`, so TSan, which builds no `fips_core_host_test`, still
has it. `fips_fuzz_settle` is in both fuzz build/run lists, with
`libfips-core/fuzz/corpus/fips_fuzz_settle`. No workflow edit is needed.
Local VM/host evidence is not hosted CI acceptance.

## Complete pinned upstream inventory

### `model/tests/classify.rs`

| Upstream test (attribute line) | Disposition | C coverage / reason |
|---|---|---|
| `rule_1_a_msg1_from_an_identity_not_held_installs_the_peer` (L9) | ported | Original model assertion body in `settle/model_tests/`; independent C judge replay, full state and judgment. |
| `rule_2_a_changed_epoch_is_a_restart` (L26) | ported | Original model assertion body in `settle/model_tests/`; independent C judge replay, full state and judgment. |
| `rule_3_1_a_resend_of_the_setup_msg1_draws_the_same_msg2` (L49) | ported | Original model assertion body in `settle/model_tests/`; independent C judge replay, full state and judgment. |
| `rule_3_2_a_copy_with_a_rewritten_header_is_discarded` (L66) | ported | Original model assertion body in `settle/model_tests/`; independent C judge replay, full state and judgment. |
| `rule_3_3_any_other_msg1_on_a_young_link_replaces_the_peer` (L82) | ported | Original model assertion body in `settle/model_tests/`; independent C judge replay, full state and judgment. |
| `rule_3_3_a_refused_replacement_is_recorded_so_its_resends_are_copies` (L101) | ported | Original model assertion body in `settle/model_tests/`; independent C judge replay, full state and judgment. |
| `rule_4_1_an_eligible_copy_off_a_reachable_link_is_discarded` (L127) | ported | Original model assertion body in `settle/model_tests/`; independent C judge replay, full state and judgment. |
| `rule_4_1_an_eligible_msg1_off_an_unreachable_link_goes_on_to_the_next_rule` (L145) | ported | Original model assertion body in `settle/model_tests/`; independent C judge replay, full state and judgment. |
| `rule_4_2_while_a_pending_session_is_held_only_its_arming_msg1_is_answered` (L163) | ported | Original model assertion body in `settle/model_tests/`; independent C judge replay, full state and judgment. |
| `a_fresh_msg1_under_a_responder_pending_displaces_it_as_the_peers_rekey` (L194) | ported | Original model assertion body in `settle/model_tests/`; independent C judge replay, full state and judgment. |
| `rule_4_3_an_eligible_copy_the_record_holds_is_discarded` (L216) | ported | Original model assertion body in `settle/model_tests/`; independent C judge replay, full state and judgment. |
| `rule_4_4_a_rekey_msg1_during_this_nodes_own_rekey_is_discarded_by_the_smaller_node` (L232) | ported | Original model assertion body in `settle/model_tests/`; independent C judge replay, full state and judgment. |
| `rule_4_5_an_eligible_msg1_on_the_link_is_the_peers_rekey` (L252) | ported | Original model assertion body in `settle/model_tests/`; independent C judge replay, full state and judgment. |

### `model/tests/close.rs`

| Upstream test (attribute line) | Disposition | C coverage / reason |
|---|---|---|
| `the_losing_handshakes_connection_is_closed_and_no_disconnect_is_sent` (L26) | ported | Original model assertion body in `settle/model_tests/`; independent C judge replay, full state and judgment. |
| `a_connectionless_losing_link_closes_nothing` (L48) | ported | Original model assertion body in `settle/model_tests/`; independent C judge replay, full state and judgment. |
| `a_connection_a_remaining_link_still_needs_is_kept_open` (L57) | ported | Original model assertion body in `settle/model_tests/`; independent C judge replay, full state and judgment. |
| `after_a_crossing_each_end_needs_only_its_kept_links_setup_address` (L79) | ported | Original model assertion body in `settle/model_tests/`; independent C judge replay, full state and judgment. |
| `a_reaped_attempts_connection_is_closed_unless_a_live_link_needs_it` (L88) | ported | Original model assertion body in `settle/model_tests/`; independent C judge replay, full state and judgment. |

### `model/tests/crossing.rs`

| Upstream test (attribute line) | Disposition | C coverage / reason |
|---|---|---|
| `the_tie_break_moves_the_smaller_node_onto_its_own_dial` (L35) | ported | Original model assertion body in `settle/model_tests/`; independent C judge replay, full state and judgment. |
| `the_tie_break_keeps_the_larger_nodes_inbound_handshake` (L50) | ported | Original model assertion body in `settle/model_tests/`; independent C judge replay, full state and judgment. |
| `both_ends_of_a_crossing_settle_on_the_handshake_the_smaller_node_dialed` (L58) | ported | Original model assertion body in `settle/model_tests/`; independent C judge replay, full state and judgment. |
| `a_held_link_this_node_dialed_moves_onto_its_later_dial_whatever_the_ordering` (L72) | ported | Original model assertion body in `settle/model_tests/`; independent C judge replay, full state and judgment. |
| `a_msg2_with_a_changed_epoch_is_not_a_cross_connection` (L91) | ported | Original model assertion body in `settle/model_tests/`; independent C judge replay, full state and judgment. |
| `a_msg1_that_arrives_on_the_link_after_the_peer_is_held_is_a_replacement_the_heard_floor_refuses` (L107) | ported | Original model assertion body in `settle/model_tests/`; independent C judge replay, full state and judgment. |
| `a_msg1_that_arrives_off_the_link_after_the_peer_is_held_is_a_redial_its_first_frame_settles` (L125) | ported | Original model assertion body in `settle/model_tests/`; independent C judge replay, full state and judgment. |
| `after_a_late_second_dial_the_peers_first_frame_under_the_old_session_moves_back` (L149) | ported | Original model assertion body in `settle/model_tests/`; independent C judge replay, full state and judgment. |
| `after_a_late_second_dial_the_peers_first_frame_under_the_new_session_drops_the_old` (L173) | ported | Original model assertion body in `settle/model_tests/`; independent C judge replay, full state and judgment. |
| `a_stored_msg2_sent_after_the_peer_is_held_elsewhere_installs_nothing` (L194) | ported | Original model assertion body in `settle/model_tests/`; independent C judge replay, full state and judgment. |
| `a_stored_msg2_sent_with_no_peer_held_installs_the_peer` (L222) | ported | Original model assertion body in `settle/model_tests/`; independent C judge replay, full state and judgment. |
| `a_dial_on_the_peers_aged_link_completing_while_held_is_left_open` (L245) | ported | Original model assertion body in `settle/model_tests/`; independent C judge replay, full state and judgment. |

### `model/tests/gates.rs`

| Upstream test (attribute line) | Disposition | C coverage / reason |
|---|---|---|
| `the_unheard_floor_refuses_a_replacement_until_the_peering_is_one_second_old` (L23) | ported | Original model assertion body in `settle/model_tests/`; independent C judge replay, full state and judgment. |
| `the_heard_floor_refuses_a_replacement_within_fifteen_seconds_of_the_last_frame` (L36) | ported | Original model assertion body in `settle/model_tests/`; independent C judge replay, full state and judgment. |
| `the_heard_floor_counts_from_installation_when_no_frame_has_arrived` (L48) | ported | Original model assertion body in `settle/model_tests/`; independent C judge replay, full state and judgment. |
| `heard_from_starts_at_the_first_frame_for_a_peering_installed_from_a_msg1` (L64) | ported | Original model assertion body in `settle/model_tests/`; independent C judge replay, full state and judgment. |
| `the_dampener_refuses_until_fifteen_seconds_after_the_last_accepted_restart` (L79) | ported | Original model assertion body in `settle/model_tests/`; independent C judge replay, full state and judgment. |
| `between_the_floors_and_the_ceiling_the_model_refuses_only_while_dampened` (L125) | ported | Original model assertion body in `settle/model_tests/`; independent C judge replay, full state and judgment. |
| `a_replacement_at_a_msg1_stamps_the_dampener_only_if_the_old_peering_was_heard` (L135) | ported | Original model assertion body in `settle/model_tests/`; independent C judge replay, full state and judgment. |
| `a_restart_found_at_this_nodes_own_msg2_does_not_stamp_the_dampener` (L148) | ported | Original model assertion body in `settle/model_tests/`; independent C judge replay, full state and judgment. |
| `a_restart_revealed_in_a_rekey_msg2_keeps_the_link_and_does_not_stamp_the_dampener` (L169) | ported | Original model assertion body in `settle/model_tests/`; independent C judge replay, full state and judgment. |

### `model/tests/loops.rs`

| Upstream test (attribute line) | Disposition | C coverage / reason |
|---|---|---|
| `the_proof_that_would_make_four_split_redial_swaps_in_a_row_is_refused_and_the_peer_barred` (L35) | ported | Original model assertion body in `settle/model_tests/`; independent C judge replay, full state and judgment. |
| `a_readable_session_frame_since_the_last_swap_starts_the_chain_again` (L51) | ported | Original model assertion body in `settle/model_tests/`; independent C judge replay, full state and judgment. |
| `unreadable_frames_inside_the_grace_or_none_at_all_show_no_split` (L68) | ported | Original model assertion body in `settle/model_tests/`; independent C judge replay, full state and judgment. |
| `split_swaps_more_than_ten_minutes_apart_never_join` (L87) | ported | Original model assertion body in `settle/model_tests/`; independent C judge replay, full state and judgment. |
| `a_barred_identitys_msg1_and_this_nodes_dial_to_it_are_refused_until_the_bar_ends` (L98) | ported | Original model assertion body in `settle/model_tests/`; independent C judge replay, full state and judgment. |
| `an_adoption_on_the_held_link_ends_the_chain` (L121) | ported | Original model assertion body in `settle/model_tests/`; independent C judge replay, full state and judgment. |
| `the_proof_that_would_make_six_alternating_redial_swaps_is_refused_and_the_peer_barred_whatever_the_session_frames` (L173) | ported | Original model assertion body in `settle/model_tests/`; independent C judge replay, full state and judgment. |
| `five_alternating_redial_swaps_all_run` (L195) | ported | Original model assertion body in `settle/model_tests/`; independent C judge replay, full state and judgment. |
| `a_redial_swap_on_the_held_transport_starts_the_alternating_count_again` (L207) | ported | Original model assertion body in `settle/model_tests/`; independent C judge replay, full state and judgment. |
| `an_adoption_ends_the_alternating_chain` (L233) | ported | Original model assertion body in `settle/model_tests/`; independent C judge replay, full state and judgment. |
| `alternating_redial_swaps_more_than_ten_minutes_apart_never_join` (L255) | ported | Original model assertion body in `settle/model_tests/`; independent C judge replay, full state and judgment. |

### `model/tests/redial.rs`

| Upstream test (attribute line) | Disposition | C coverage / reason |
|---|---|---|
| `a_fresh_msg1_off_an_eligible_reachable_link_is_answered_and_leaves_the_peering_until_its_frame` (L20) | ported | Original model assertion body in `settle/model_tests/`; independent C judge replay, full state and judgment. |
| `a_fresh_msg1_off_a_young_link_is_answered_as_a_redial_and_not_held_by_the_heard_floor` (L37) | ported | Original model assertion body in `settle/model_tests/`; independent C judge replay, full state and judgment. |
| `a_frame_under_the_held_session_leaves_the_redial_pending_and_its_timeout_drops_it` (L47) | ported | Original model assertion body in `settle/model_tests/`; independent C judge replay, full state and judgment. |
| `a_fresh_msg1_off_the_link_of_an_unheard_peering_is_a_replacement_at_the_msg1_and_not_a_redial` (L60) | ported | Original model assertion body in `settle/model_tests/`; independent C judge replay, full state and judgment. |
| `a_second_redial_within_one_second_is_refused_and_a_later_one_replaces_it` (L77) | ported | Original model assertion body in `settle/model_tests/`; independent C judge replay, full state and judgment. |
| `the_swap_of_a_heard_peering_stamps_the_dampener_and_an_answered_redial_does_not` (L90) | ported | Original model assertion body in `settle/model_tests/`; independent C judge replay, full state and judgment. |
| `an_armed_redials_copy_is_a_copy_and_its_byte_identical_resend_draws_the_stored_msg2` (L107) | ported | Original model assertion body in `settle/model_tests/`; independent C judge replay, full state and judgment. |
| `a_redial_whose_peering_is_lost_first_installs_the_peer_at_its_frame` (L121) | ported | Original model assertion body in `settle/model_tests/`; independent C judge replay, full state and judgment. |
| `a_redial_proven_at_the_held_address_from_another_transport_moves_the_held_link_onto_its_session` (L145) | ported | Original model assertion body in `settle/model_tests/`; independent C judge replay, full state and judgment. |
| `a_redial_proven_at_its_own_address_on_another_transport_replaces_the_peering` (L161) | ported | Original model assertion body in `settle/model_tests/`; independent C judge replay, full state and judgment. |
| `a_redial_proven_from_a_third_transport_not_of_the_held_link_replaces_the_peering` (L170) | ported | Original model assertion body in `settle/model_tests/`; independent C judge replay, full state and judgment. |
| `an_adopted_redials_msg1_sent_again_is_refused_and_opens_no_redial` (L183) | ported | Original model assertion body in `settle/model_tests/`; independent C judge replay, full state and judgment. |
| `a_redial_within_the_dampener_of_an_adoption_is_refused` (L194) | ported | Original model assertion body in `settle/model_tests/`; independent C judge replay, full state and judgment. |

### `model/tests/roam.rs`

| Upstream test (attribute line) | Disposition | C coverage / reason |
|---|---|---|
| `a_switch_of_the_active_path_moves_the_peer_there_and_is_no_transition` (L9) | ported | Original model assertion body in `settle/model_tests/`; independent C judge replay, full state and judgment. |
| `a_switch_with_no_peer_held_changes_nothing` (L28) | ported | Original model assertion body in `settle/model_tests/`; independent C judge replay, full state and judgment. |
| `a_frame_from_a_new_address_on_the_one_paths_transport_roams_the_peer` (L36) | ported | Original model assertion body in `settle/model_tests/`; independent C judge replay, full state and judgment. |
| `a_frame_from_another_transport_moves_nothing_at_one_path` (L46) | ported | Original model assertion body in `settle/model_tests/`; independent C judge replay, full state and judgment. |
| `a_frame_from_a_new_address_moves_nothing_while_the_link_holds_several_paths` (L75) | ported | Original model assertion body in `settle/model_tests/`; independent C judge replay, full state and judgment. |
| `a_path_message_from_a_new_address_moves_nothing_on_a_link_that_runs_multipath` (L95) | ported | Original model assertion body in `settle/model_tests/`; independent C judge replay, full state and judgment. |
| `a_follow_of_the_path_the_peer_is_at_moves_the_peer_and_is_no_transition` (L109) | ported | Original model assertion body in `settle/model_tests/`; independent C judge replay, full state and judgment. |
| `a_follow_of_another_path_leaves_the_peer` (L128) | ported | Original model assertion body in `settle/model_tests/`; independent C judge replay, full state and judgment. |
| `a_frame_at_a_node_with_no_bundle_roams_the_peer_from_any_transport` (L145) | ported | Original model assertion body in `settle/model_tests/`; independent C judge replay, full state and judgment. |

### `tests/candidates.rs`

| Upstream test (attribute line) | Disposition | C coverage / reason |
|---|---|---|
| `both_late_dial_candidates_settle_a_late_second_dial_answered_in_the_other_order` (L57) | not ported | MUTATION: upstream's `cfg(test)`-only candidate rules (`Table::under`), which neither its production nor its test-hooks build contains; C runs the production rule. Its 12 candidate tables are not replayed; its 120 production-rule table operations are. |
| `the_aged_move_candidate_has_the_pending_a_dial_on_the_aged_link_leaves_adopted_and_every_rule_answers_the_rekey` (L74) | not ported | MUTATION: upstream's `cfg(test)`-only candidate rules (`Table::under`), which neither its production nor its test-hooks build contains; C runs the production rule. Its 18 candidate tables are not replayed; its 119 production-rule table operations are. |

### `tests/cmp.rs`

| Upstream test (attribute line) | Disposition | C coverage / reason |
|---|---|---|
| `the_core_agrees_with_the_model_on_every_model_table_history` (L639) | ported | World replay (`FipsDiffSettleWorld*`): 926 core table operations and 376 model steps, outputs and state digests compared. |
| `a_held_peers_reachability_reads_the_bundles_active_path_not_the_cores_record` (L670) | ported | World replay (`FipsDiffSettleWorld*`): 20 core table operations, outputs and state digests compared. |
| `every_named_difference_from_the_model_still_differs` (L776) | ported | World replay (`FipsDiffSettleWorld*`): 180 core table operations and 86 model steps, outputs and state digests compared. |

### `tests/explore.rs`

| Upstream test (attribute line) | Disposition | C coverage / reason |
|---|---|---|
| `a_replayed_path_rebuilds_the_same_world` (L402) | not ported | HARNESS: checks the explorer's path replay and digest, which C does not port (it runs upstream as the oracle); it passes at the pin in the capture run; its 50559 model steps are replayed. |

### `tests/faults.rs`

| Upstream test (attribute line) | Disposition | C coverage / reason |
|---|---|---|
| `every_guard_switch_turns_each_test_it_names_red_and_each_passes_with_none` (L2309) | not ported | META: `capture-settle-worlds.sh` runs it at the pin before capturing (181 rows, 2 rekey rows, 276 tests, every one red under its switch and green with none), qualifying the oracle harness it captures from; its 51 harness guards mutate that Rust harness, not the core. C: `FipsSettleFaults` kills all 128 core and 10 C-local mutations. |

### `tests/gates.rs`

| Upstream test (attribute line) | Disposition | C coverage / reason |
|---|---|---|
| `the_unheard_floor_refuses_until_one_second_and_accepts_at_it` (L78) | ported | `test_settle_gates.c`: same-named adapted upstream test |
| `the_heard_floor_counts_from_the_last_frame` (L91) | ported | `test_settle_gates.c`: same-named adapted upstream test |
| `the_heard_floor_counts_from_installation_when_no_frame_has_arrived` (L101) | ported | `test_settle_gates.c`: same-named adapted upstream test |
| `the_dampener_refuses_until_its_ceiling_after_the_last_accepted_restart` (L111) | ported | `test_settle_gates.c`: same-named adapted upstream test |
| `an_own_msg2_restart_goes_through_the_gate_and_is_accepted_inside_its_floors` (L136) | ported | `test_settle_gates.c`: same-named adapted upstream test |
| `an_own_msg2_restart_does_not_stamp_the_dampener` (L159) | ported | `test_settle_gates.c`: same-named adapted upstream test |
| `the_replay_memory_refuses_an_ephemeral_that_already_promoted_an_unheard_peering` (L173) | ported | `test_settle_gates.c`: same-named adapted upstream test |
| `the_replay_memory_holds_at_most_eight` (L201) | ported | `test_settle_gates.c`: same-named adapted upstream test |
| `a_frame_forgets_the_replay_memory_and_the_silent_sessions` (L226) | ported | `test_settle_gates.c`: same-named adapted upstream test |
| `silent_sessions_start_a_refusal_at_the_third_in_a_row` (L252) | ported | `test_settle_gates.c`: same-named adapted upstream test |
| `each_further_silent_session_doubles_the_refusal_up_to_its_cap` (L298) | ported | `test_settle_gates.c`: same-named adapted upstream test |
| `gate_memory_holds_no_entry_once_an_identitys_state_has_lapsed` (L330) | ported | `test_settle_gates.c`: same-named adapted upstream test |
| `the_refused_count_goes_with_its_silent_session_record` (L388) | ported | `test_settle_gates.c`: same-named adapted upstream test |
| `the_default_intervals_are_the_frcs` (L433) | ported | `test_settle_model.c`: independent model defaults compared to gate intervals. |
| `the_gates_agree_with_the_model_on_every_gate_history` (L661) | ported | All 13 original histories, paired production C gates and independent C judge in differential replay; `FipsSettleExplore` extends the same `Beside` rule to every history up to depth 5 over the same event constructors. |
| `a_redial_is_not_held_by_the_heard_floor` (L771) | ported | `test_settle_gates.c`: same-named adapted upstream test |
| `the_redial_memory_refuses_a_seen_ephemeral_and_a_full_memory_until_it_ages_out` (L788) | ported | `test_settle_gates.c`: same-named adapted upstream test |
| `the_swap_stamps_the_dampener_only_for_a_heard_peering_and_clears_the_redial_memory` (L813) | ported | `test_settle_gates.c`: same-named adapted upstream test |
| `the_redial_memory_outlives_a_frame_and_the_lapse_of_the_rest_of_the_identitys_memory` (L849) | ported | `test_settle_gates.c`: same-named adapted upstream test |
| `the_redial_memory_outlives_the_first_frame_of_a_heard_session_and_a_move` (L870) | ported | `test_settle_gates.c`: same-named adapted upstream test |
| `the_proof_that_would_make_four_consecutive_split_redial_swaps_of_one_identity_trips` (L924) | ported | `test_settle_gates.c`: same-named adapted upstream test |
| `three_consecutive_split_redial_swaps_do_not_trip` (L939) | ported | `test_settle_gates.c`: same-named adapted upstream test |
| `a_redial_swap_with_a_readable_frame_since_the_last_starts_a_new_chain` (L947) | ported | `test_settle_gates.c`: same-named adapted upstream test |
| `a_redial_swap_whose_unreadable_frames_all_fall_within_the_grace_starts_a_new_chain` (L962) | ported | `test_settle_gates.c`: same-named adapted upstream test |
| `a_redial_swap_with_no_unreadable_frame_since_the_last_starts_a_new_chain` (L975) | ported | `test_settle_gates.c`: same-named adapted upstream test |
| `split_redial_swaps_more_than_the_window_apart_do_not_join` (L987) | ported | `test_settle_gates.c`: same-named adapted upstream test |
| `split_redial_swaps_two_hundred_seconds_apart_trip` (L999) | ported | `test_settle_gates.c`: same-named adapted upstream test |
| `a_redial_swap_at_a_new_epoch_starts_a_new_chain` (L1007) | ported | `test_settle_gates.c`: same-named adapted upstream test |
| `a_bar_lasts_its_length_and_then_lapses` (L1018) | ported | `test_settle_gates.c`: same-named adapted upstream test |
| `a_second_bar_within_the_horizon_doubles_up_to_the_cap` (L1033) | ported | `test_settle_gates.c`: same-named adapted upstream test |
| `a_bar_after_the_horizon_starts_again_at_the_base_length` (L1051) | ported | `test_settle_gates.c`: same-named adapted upstream test |
| `unbar_clears_the_bar_and_the_chain_and_keeps_the_escalation` (L1069) | ported | `test_settle_gates.c`: same-named adapted upstream test |
| `gate_refuses_every_source_from_a_barred_identity` (L1091) | ported | `test_settle_gates.c`: same-named adapted upstream test |
| `heard_framed_and_forget_never_drop_a_running_bar_or_chain` (L1115) | ported | `test_settle_gates.c`: same-named adapted upstream test |
| `lapse_keeps_an_identity_with_a_running_bar_and_drops_a_lapsed_one` (L1142) | ported | `test_settle_gates.c`: same-named adapted upstream test |
| `the_proof_that_would_make_six_consecutive_alternating_redial_swaps_of_one_identity_trips` (L1178) | ported | `test_settle_gates.c`: same-named adapted upstream test |
| `five_consecutive_alternating_redial_swaps_do_not_trip` (L1198) | ported | `test_settle_gates.c`: same-named adapted upstream test |
| `a_redial_swap_on_the_held_transport_clears_the_alternating_chain` (L1209) | ported | `test_settle_gates.c`: same-named adapted upstream test |
| `alternating_redial_swaps_more_than_the_window_apart_do_not_join` (L1225) | ported | `test_settle_gates.c`: same-named adapted upstream test |
| `an_alternating_redial_swap_at_a_new_epoch_starts_a_new_chain` (L1237) | ported | `test_settle_gates.c`: same-named adapted upstream test |
| `lapse_keeps_an_identity_whose_alternating_chain_still_joins` (L1248) | ported | `test_settle_gates.c`: same-named adapted upstream test |
| `an_alternating_trip_within_the_horizon_of_a_split_bar_doubles_it` (L1266) | ported | `test_settle_gates.c`: same-named adapted upstream test |

### `tests/join.rs`

| Upstream test (attribute line) | Disposition | C coverage / reason |
|---|---|---|
| `each_rekey_output_routes_to_the_core_or_the_shell` (L210) | ported | `test_settle_join.c`: adapted upstream routing/lifecycle assertions; borrowed owners and real rekey/path machines. |
| `each_bundle_output_mirrors_to_its_input` (L379) | ported | `test_settle_join.c`: adapted upstream routing/lifecycle assertions; borrowed owners and real rekey/path machines. |
| `a_bundle_output_at_a_removal_reaches_no_link` (L396) | ported | `test_settle_join.c`: adapted upstream routing/lifecycle assertions; borrowed owners and real rekey/path machines. |
| `a_released_path_goes_to_the_link_moved_off` (L408) | ported | `test_settle_join.c`: adapted upstream routing/lifecycle assertions; borrowed owners and real rekey/path machines. |
| `a_roam_is_moved_and_a_bind_is_a_live_path` (L458) | ported | `test_settle_join.c`: adapted upstream routing/lifecycle assertions; borrowed owners and real rekey/path machines. |
| `a_standby_paths_roam_is_moved_and_not_marked_a_roam` (L501) | ported | `test_settle_join.c`: adapted upstream routing/lifecycle assertions; borrowed owners and real rekey/path machines. |
| `a_steps_outputs_come_back_in_order` (L528) | ported | `test_settle_join.c`: adapted upstream routing/lifecycle assertions; borrowed owners and real rekey/path machines. |
| `a_rekey_step_through_join_allocates_nothing` (L613) | covered-by | The C iterator borrows the original output owner (pointer-identity checks), has no allocator calls and builds no intermediate output collection; Rust's thread allocation counter is not translated. |
| `a_start_mirrors_the_original_path_as_live` (L831) | ported | `test_settle_join.c`: adapted upstream routing/lifecycle assertions; borrowed owners and real rekey/path machines. |
| `a_move_refused_for_another_key_leaves_both_machines_as_they_were` (L882) | ported | `test_settle_join.c`: adapted upstream routing/lifecycle assertions; borrowed owners and real rekey/path machines. |
| `a_stop_files_what_the_rekey_machine_carried` (L948) | ported | `test_settle_join.c`: adapted upstream routing/lifecycle assertions; borrowed owners and real rekey/path machines. |

### `tests/joint/explore.rs`

| Upstream test (attribute line) | Disposition | C coverage / reason |
|---|---|---|
| `two_worlds_on_one_path_have_one_digest` (L33) | not ported | HARNESS: checks the joint explorer's digest, keys and exemptions, which C does not port (it runs upstream as the oracle); it passes at the pin in the capture run; its 41973 core table operations are replayed. |
| `a_state_differing_only_inside_a_machine_has_its_own_key` (L112) | not ported | HARNESS: checks the joint explorer's digest, keys and exemptions, which C does not port (it runs upstream as the oracle); it passes at the pin in the capture run; its 34 core table operations are replayed. |
| `each_breach_the_pins_hold_is_exempted_by_its_own_cause_and_a_settled_pair_by_none` (L281) | not ported | HARNESS: checks the joint explorer's digest, keys and exemptions, which C does not port (it runs upstream as the oracle); it passes at the pin in the capture run; its 4061 core table operations and 1892 model steps are replayed. |

### `tests/joint/feeds.rs`

| Upstream test (attribute line) | Disposition | C coverage / reason |
|---|---|---|
| `an_on_pair_with_a_candidate_becomes_capable_and_holds_a_second_path` (L214) | ported | World replay (`FipsDiffSettleWorld*`): 2083 core table operations and 2068 model steps, outputs and state digests compared. |
| `an_on_end_against_an_off_end_stays_not_capable_within_the_probe_budget` (L233) | ported | World replay (`FipsDiffSettleWorld*`): 2166 core table operations and 71 model steps, outputs and state digests compared. |
| `a_capable_live_peer_is_not_dialled_and_a_stale_or_not_capable_one_is` (L254) | ported | World replay (`FipsDiffSettleWorld*`): 2298 core table operations, outputs and state digests compared. |
| `a_rekey_answer_goes_on_the_arrival_path_at_on_and_the_established_link_at_off` (L312) | ported | World replay (`FipsDiffSettleWorld*`): 3488 core table operations and 3465 model steps, outputs and state digests compared. |
| `a_closed_connection_on_a_link_of_two_paths_fails_that_path_and_keeps_the_link` (L377) | ported | World replay (`FipsDiffSettleWorld*`): 2085 core table operations, outputs and state digests compared. |
| `a_path_message_roams_a_one_path_link_at_off_and_not_at_on` (L417) | ported | World replay (`FipsDiffSettleWorld*`): 39 core table operations, outputs and state digests compared. |

### `tests/joint/machines.rs`

| Upstream test (attribute line) | Disposition | C coverage / reason |
|---|---|---|
| `two_peers_machines_rekey_and_both_cut_over_on_one_session` (L1246) | not ported | HARNESS: checks the joint machine composition (upstream's rekey and path machines over the test-only stub IK profile), which C does not port (it runs upstream as the oracle); it passes at the pin in the capture run; it makes no core or model call. |
| `a_move_keeps_the_record_the_link_age_and_renews_the_bundle` (L1314) | not ported | HARNESS: checks the joint machine composition (upstream's rekey and path machines over the test-only stub IK profile), which C does not port (it runs upstream as the oracle); it passes at the pin in the capture run; it makes no core or model call. |
| `an_abstract_far_ends_frame_opens_at_the_machine_holding_its_session` (L1378) | not ported | HARNESS: checks the joint machine composition (upstream's rekey and path machines over the test-only stub IK profile), which C does not port (it runs upstream as the oracle); it passes at the pin in the capture run; it makes no core or model call. |
| `a_disabled_bundle_takes_a_candidate_as_a_poll_and_an_enabled_one_holds_it` (L1410) | not ported | HARNESS: checks the joint machine composition (upstream's rekey and path machines over the test-only stub IK profile), which C does not port (it runs upstream as the oracle); it passes at the pin in the capture run; it makes no core or model call. |

### `tests/joint/names.rs`

| Upstream test (attribute line) | Disposition | C coverage / reason |
|---|---|---|
| `the_stub_keys_keep_the_worlds_address_order_in_both_flips` (L240) | not ported | HARNESS: checks the joint harness's test-only stub IK names, which C does not port (it runs upstream as the oracle); it passes at the pin in the capture run; it makes no core or model call. |
| `an_abstract_msg1_reads_as_the_ik_msg1_of_its_handshake` (L264) | not ported | HARNESS: checks the joint harness's test-only stub IK names, which C does not port (it runs upstream as the oracle); it passes at the pin in the capture run; it makes no core or model call. |
| `an_abstract_msg2_reads_as_the_ik_msg2_of_its_handshake` (L307) | not ported | HARNESS: checks the joint harness's test-only stub IK names, which C does not port (it runs upstream as the oracle); it passes at the pin in the capture run; it makes no core or model call. |
| `an_abstract_frame_opens_only_under_its_handshake` (L344) | not ported | HARNESS: checks the joint harness's test-only stub IK names, which C does not port (it runs upstream as the oracle); it passes at the pin in the capture run; it makes no core or model call. |
| `the_stub_profile_selects_the_rows_the_link_profile_does_but_those_of_a_third_message` (L386) | not ported | HARNESS: checks the joint harness's test-only stub IK names, which C does not port (it runs upstream as the oracle); it passes at the pin in the capture run; it makes no core or model call. |

### `tests/joint/oracle.rs`

| Upstream test (attribute line) | Disposition | C coverage / reason |
|---|---|---|
| `one_view_reads_a_restart_on_both_sides_of_the_core` (L644) | not ported | HARNESS: checks a joint oracle predicate, which C does not port (it runs upstream as the oracle); it passes at the pin in the capture run; its 140 core table operations and 1603 model steps are replayed. |
| `one_view_reads_the_session_a_move_built_from` (L691) | not ported | HARNESS: checks a joint oracle predicate, which C does not port (it runs upstream as the oracle); it passes at the pin in the capture run; its 87 core table operations and 605 model steps are replayed. |
| `one_view_fires_on_a_planted_identity` (L713) | not ported | HARNESS: checks a joint oracle predicate, which C does not port (it runs upstream as the oracle); it passes at the pin in the capture run; its 17 core table operations are replayed. |
| `leases_fire_on_a_free_the_shell_lost` (L787) | not ported | HARNESS: checks a joint oracle predicate, which C does not port (it runs upstream as the oracle); it passes at the pin in the capture run; its 32 core table operations and 65 model steps are replayed. |
| `no_orphan_fires_on_a_machine_past_its_peer` (L808) | not ported | HARNESS: checks a joint oracle predicate, which C does not port (it runs upstream as the oracle); it passes at the pin in the capture run; its 18 core table operations and 16 model steps are replayed. |
| `mirrored_fires_on_a_path_the_core_did_not_take` (L831) | not ported | HARNESS: checks a joint oracle predicate, which C does not port (it runs upstream as the oracle); it passes at the pin in the capture run; its 2102 core table operations and 4144 model steps are replayed. |
| `delivered_matches_each_output_to_its_input` (L868) | not ported | HARNESS: checks a joint oracle predicate, which C does not port (it runs upstream as the oracle); it passes at the pin in the capture run; its 84 core table operations and 201 model steps are replayed. |
| `attributed_reads_a_roamed_link_as_the_node_does` (L920) | not ported | HARNESS: checks a joint oracle predicate, which C does not port (it runs upstream as the oracle); it passes at the pin in the capture run; its 36 core table operations and 26 model steps are replayed. |
| `each_machine_predicate_fires_on_a_planted_state` (L969) | not ported | HARNESS: checks a joint oracle predicate, which C does not port (it runs upstream as the oracle); it passes at the pin in the capture run; its 49 core table operations are replayed. |
| `each_path_check_fires_on_a_planted_output` (L1155) | not ported | HARNESS: checks a joint oracle predicate, which C does not port (it runs upstream as the oracle); it passes at the pin in the capture run; it makes no core or model call. |

### `tests/joint/parity.rs`

| Upstream test (attribute line) | Disposition | C coverage / reason |
|---|---|---|
| `every_shared_schedule_gives_its_trace_on_the_model_of_the_node` (L318) | not ported | LEGACY: checks upstream's Rust model of the deployed `master` (or `maint`) node, a release C does not ship; it makes no core or model call. Deployed 0.5.x interop is qualified through upstream's proto/rekey legacy models (`FipsDiffRekeyLegacy`). |
| `every_shared_schedule_gives_its_trace_on_joint_nodes` (L337) | ported | World replay (`FipsDiffSettleWorld*`): 14719 core table operations, outputs and state digests compared. |

### `tests/joint/party.rs`

| Upstream test (attribute line) | Disposition | C coverage / reason |
|---|---|---|
| `a_crossing_on_a_connection_oriented_transport_leaves_the_smaller_node_at_its_dials_pair_on_real_machines` (L3108) | ported | World replay (`FipsDiffSettleWorld*`): 30 core table operations, outputs and state digests compared. |
| `a_crossing_settles_on_one_session_on_real_machines` (L3125) | ported | World replay (`FipsDiffSettleWorld*`): 141 core table operations and 65 model steps, outputs and state digests compared. |
| `a_rekey_cuts_over_at_both_ends_and_the_old_session_drains` (L3141) | ported | World replay (`FipsDiffSettleWorld*`): 48 core table operations, outputs and state digests compared. |
| `after_a_frame_from_another_transport_sends_stay_on_the_active_path` (L3174) | ported | World replay (`FipsDiffSettleWorld*`): 50 core table operations, outputs and state digests compared. |
| `a_restart_revealed_in_a_rekey_msg2_reaches_the_core` (L3226) | ported | World replay (`FipsDiffSettleWorld*`): 69 core table operations and 57 model steps, outputs and state digests compared. |
| `a_fresh_msg1_on_a_young_link_reaches_the_gates` (L3271) | ported | World replay (`FipsDiffSettleWorld*`): 20 core table operations, outputs and state digests compared. |
| `a_one_path_roam_reaches_the_link_record` (L3299) | ported | World replay (`FipsDiffSettleWorld*`): 19 core table operations and 8 model steps, outputs and state digests compared. |
| `a_peer_silent_for_the_link_dead_timeout_is_removed_then_and_redialled` (L3345) | ported | World replay (`FipsDiffSettleWorld*`): 28 core table operations, outputs and state digests compared. |
| `a_peer_silent_past_the_link_dead_timeout_on_a_link_of_several_paths_is_removed_and_the_pair_heals` (L3405) | ported | World replay (`FipsDiffSettleWorld*`): 4061 core table operations and 3846 model steps, outputs and state digests compared. |
| `every_start_settles_scripted_off_with_off` (L3478) | ported | World replay (`FipsDiffSettleWorld*`): 1453 core table operations and 1317 model steps, outputs and state digests compared. |
| `an_on_link_replacement_in_a_rekeys_drain_is_held_by_the_heard_floor_off_with_off_and_on_with_on` (L3514) | ported | World replay (`FipsDiffSettleWorld*`): 396 core table operations and 256 model steps, outputs and state digests compared. |
| `start_6_shows_its_split_and_start_7_a_stray_pending_its_rekey_displaces_on_real_machines` (L3567) | ported | World replay (`FipsDiffSettleWorld*`): 350 core table operations and 459 model steps, outputs and state digests compared. |

### `tests/joint/pins.rs`

| Upstream test (attribute line) | Disposition | C coverage / reason |
|---|---|---|
| `a_crossing_moved_onto_the_pair_of_the_peers_dial_keeps_that_connection_open` (L23) | ported | World replay (`FipsDiffSettleWorld*`): 56 core table operations, outputs and state digests compared. |
| `a_proven_path_whose_connection_failed_is_not_counted_in_use_without_a_connection` (L77) | not ported | IGNORED: upstream `#[ignore]`s it at the pin as a known defect of its own bundle model ("the bundle asks for a connection only for a path it admitted from a candidate or whose connect failed, never after a failed send"); it runs nowhere upstream. |
| `a_frame_from_another_transport_leaves_the_cores_record_of_the_peer_at_the_active_path` (L189) | ported | World replay (`FipsDiffSettleWorld*`): 50 core table operations, outputs and state digests compared. |
| `a_switch_moves_the_cores_record_of_the_peer_to_the_new_active_path` (L209) | ported | World replay (`FipsDiffSettleWorld*`): 2085 core table operations, outputs and state digests compared. |
| `a_msg1_from_a_capable_peers_setup_pair_with_no_path_is_off_the_link` (L240) | ported | World replay (`FipsDiffSettleWorld*`): 2090 core table operations, outputs and state digests compared. |
| `a_switch_to_a_path_that_is_not_live_leaves_it_acknowledged_in_the_core` (L263) | ported | World replay (`FipsDiffSettleWorld*`): 2086 core table operations, outputs and state digests compared. |
| `a_msg1_from_the_pair_a_frame_from_another_transport_came_from_is_off_the_link` (L296) | ported | World replay (`FipsDiffSettleWorld*`): 55 core table operations, outputs and state digests compared. |
| `a_msg1_from_the_pair_a_frame_moved_the_cores_record_to_whose_path_is_probing_is_off_the_link` (L321) | ported | World replay (`FipsDiffSettleWorld*`): 2132 core table operations, outputs and state digests compared. |

### `tests/joint/runs.rs`

| Upstream test (attribute line) | Disposition | C coverage / reason |
|---|---|---|
| `every_start_settles_scripted_on_with_on` (L72) | ported | World replay (`FipsDiffSettleWorld*`): 12403 core table operations and 11505 model steps, outputs and state digests compared. |
| `simultaneous_rekeys_settle_on_one_session` (L88) | ported | World replay (`FipsDiffSettleWorld*`): 109 core table operations and 62 model steps, outputs and state digests compared. |
| `a_rekey_msg1_answered_as_a_redial_off_the_link_is_refused_as_a_copy_when_it_comes_on_the_link` (L135) | ported | World replay (`FipsDiffSettleWorld*`): 40 core table operations and 26 model steps, outputs and state digests compared. |
| `a_copy_of_an_answered_rekey_msg1_after_a_move_is_refused_as_answered_before` (L224) | ported | World replay (`FipsDiffSettleWorld*`): 41 core table operations, outputs and state digests compared. |

### `tests/joint/starts.rs`

| Upstream test (attribute line) | Disposition | C coverage / reason |
|---|---|---|
| `a_crossing_while_capability_probes_are_out_renews_the_bundle_and_keeps_both_ends_mirrored` (L505) | ported | World replay (`FipsDiffSettleWorld*`): 2204 core table operations and 2103 model steps, outputs and state digests compared. |
| `a_carrier_loss_and_a_mandatory_switch_keep_both_ends_mirrored` (L545) | ported | World replay (`FipsDiffSettleWorld*`): 2250 core table operations and 2123 model steps, outputs and state digests compared. |
| `the_only_paths_transport_removed_orphans_the_peer_and_a_redial_settles` (L567) | ported | World replay (`FipsDiffSettleWorld*`): 85 core table operations and 54 model steps, outputs and state digests compared. |
| `a_nat_rebound_of_the_second_path_moves_it_in_the_link_record` (L596) | ported | World replay (`FipsDiffSettleWorld*`): 3571 core table operations and 2781 model steps, outputs and state digests compared. |
| `a_nat_rebound_of_the_active_path_moves_the_peer_with_it` (L617) | ported | World replay (`FipsDiffSettleWorld*`): 3571 core table operations and 2781 model steps, outputs and state digests compared. |
| `a_path_removed_at_the_peer_leaves_the_link_record` (L652) | ported | World replay (`FipsDiffSettleWorld*`): 1104 core table operations and 1279 model steps, outputs and state digests compared. |
| `a_link_retired_beside_a_dial_in_flight_keeps_the_connection_the_dial_uses` (L670) | ported | World replay (`FipsDiffSettleWorld*`): 52 core table operations, outputs and state digests compared. |

### `tests/legacy/findings.rs`

| Upstream test (attribute line) | Disposition | C coverage / reason |
|---|---|---|
| `against_a_model_of_the_node_crossed_dials_on_one_connectionless_transport_leave_the_smaller_node_on_the_link_it_dialed_smaller_first` (L132) | not ported | LEGACY: checks upstream's Rust model of the deployed `master` (or `maint`) node, a release C does not ship; its 130 model steps are replayed. Deployed 0.5.x interop is qualified through upstream's proto/rekey legacy models (`FipsDiffRekeyLegacy`). |
| `against_a_model_of_the_node_crossed_dials_on_one_connectionless_transport_leave_the_smaller_node_on_the_link_it_dialed_larger_first` (L138) | not ported | LEGACY: checks upstream's Rust model of the deployed `master` (or `maint`) node, a release C does not ship; its 130 model steps are replayed. Deployed 0.5.x interop is qualified through upstream's proto/rekey legacy models (`FipsDiffRekeyLegacy`). |
| `against_a_model_of_the_node_crossed_dials_on_a_connection_oriented_transport_leave_the_smaller_node_on_the_link_it_dialed_smaller_first` (L144) | not ported | LEGACY: checks upstream's Rust model of the deployed `master` (or `maint`) node, a release C does not ship; its 2188 model steps are replayed. Deployed 0.5.x interop is qualified through upstream's proto/rekey legacy models (`FipsDiffRekeyLegacy`). |
| `against_a_model_of_the_node_crossed_dials_on_a_connection_oriented_transport_leave_the_smaller_node_on_the_link_it_dialed_larger_first` (L150) | not ported | LEGACY: checks upstream's Rust model of the deployed `master` (or `maint`) node, a release C does not ship; its 2186 model steps are replayed. Deployed 0.5.x interop is qualified through upstream's proto/rekey legacy models (`FipsDiffRekeyLegacy`). |
| `against_a_model_of_master_a_late_second_dial_answered_in_the_other_order_splits_the_session_larger_dialer` (L168) | not ported | LEGACY: checks upstream's Rust model of the deployed `master` (or `maint`) node, a release C does not ship; its 144 model steps are replayed. Deployed 0.5.x interop is qualified through upstream's proto/rekey legacy models (`FipsDiffRekeyLegacy`). |
| `against_a_model_of_master_a_late_second_dial_answered_in_the_other_order_splits_the_session_smaller_dialer` (L174) | not ported | LEGACY: checks upstream's Rust model of the deployed `master` (or `maint`) node, a release C does not ship; its 144 model steps are replayed. Deployed 0.5.x interop is qualified through upstream's proto/rekey legacy models (`FipsDiffRekeyLegacy`). |
| `against_a_model_of_master_a_dial_on_the_peers_aged_link_leaves_a_pending_the_peers_rekey_displaces` (L187) | not ported | LEGACY: checks upstream's Rust model of the deployed `master` (or `maint`) node, a release C does not ship; its 640 model steps are replayed. Deployed 0.5.x interop is qualified through upstream's proto/rekey legacy models (`FipsDiffRekeyLegacy`). |
| `against_a_model_of_master_a_forward_wall_step_does_not_let_a_msg1_replace_a_peering_heard_just_now` (L210) | not ported | LEGACY: checks upstream's Rust model of the deployed `master` (or `maint`) node, a release C does not ship; its 22 model steps are replayed. Deployed 0.5.x interop is qualified through upstream's proto/rekey legacy models (`FipsDiffRekeyLegacy`). |

### `tests/legacy/maint.rs`

| Upstream test (attribute line) | Disposition | C coverage / reason |
|---|---|---|
| `a_path_message_reaches_the_model_as_a_frame_and_draws_no_answer` (L1386) | ported | World replay (`FipsDiffSettleWorld*`): 44 core table operations, outputs and state digests compared. |
| `a_joint_node_holds_the_model_on_the_models_frames_alone` (L1409) | ported | World replay (`FipsDiffSettleWorld*`): 16 core table operations, outputs and state digests compared. |
| `a_copy_of_the_models_msg2_to_a_dial_is_no_reply_to_an_own_rekey` (L1436) | ported | World replay (`FipsDiffSettleWorld*`): 21 core table operations, outputs and state digests compared. |

### `tests/legs.rs`

| Upstream test (attribute line) | Disposition | C coverage / reason |
|---|---|---|
| `a_dial_leg_is_reaped_at_its_deadline_and_returns_its_lease` (L72) | covered-by | `legs_test`; differential leg traces |
| `resends_follow_the_backoff_and_repeat_the_msg1_byte_for_byte` (L131) | covered-by | `legs_test`; differential leg traces |
| `a_configured_multiplier_spaces_the_resends_as_the_node_truncates_them` (L154) | covered-by | `timing_test`; four upstream differential multipliers |
| `a_dials_first_resend_comes_a_second_after_its_msg1_whatever_the_configured_interval` (L182) | covered-by | `legs_test`; differential leg traces |
| `an_mdns_directed_dial_stops_at_its_resend_cap` (L209) | covered-by | `legs_test`; differential leg traces |
| `a_responder_leg_answers_a_resend_with_its_stored_msg2_and_is_reclaimed` (L242) | covered-by | `legs_test`; differential leg traces |
| `a_poll_before_the_next_wake_does_nothing` (L273) | covered-by | `legs_test`; differential leg traces |
| `a_deadline_past_the_end_of_the_clock_saturates` (L319) | covered-by | `short_clock_test`, `timing_test` (host overflow/halving) |
| `close_returns_every_lease_and_retires_every_link` (L343) | covered-by | `legs_test`; differential leg traces |
| `a_quieted_dial_resends_nothing_more_and_is_still_reaped_at_its_deadline` (L363) | ported | `quiet_and_resends_test` in `test_settle.c`: adapted upstream assertions |
| `the_resends_alone_ask_for_each_due_resend_byte_for_byte_and_reap_no_leg_past_its_deadline` (L384) | ported | `quiet_and_resends_test` in `test_settle.c`: adapted upstream assertions |

### `tests/links.rs`

| Upstream test (attribute line) | Disposition | C coverage / reason |
|---|---|---|
| `the_index_holds_each_live_links_setup_address_and_proven_paths` (L18) | covered-by | `links_test`; differential link snapshots |
| `retiring_a_link_closes_only_addresses_no_other_live_link_uses` (L42) | covered-by | `links_test`; differential link snapshots |
| `a_retired_links_address_that_is_another_links_live_path_stays_open` (L58) | covered-by | `links_test`; differential link snapshots |
| `a_probing_path_keeps_no_connection_open` (L72) | covered-by | `links_test`; differential link snapshots |
| `a_released_path_marked_keep_closes_nothing` (L85) | covered-by | `links_test`; differential link snapshots |
| `a_released_setup_address_leaves_the_index_and_a_roamed_one_stays` (L107) | covered-by | `links_test`; differential link snapshots |
| `each_attribution_question_answers_as_the_node_does` (L163) | covered-by | `links_test`; differential link snapshots |
| `a_link_is_on_the_transports_of_its_counting_paths_and_on_its_setup_transport_only_when_it_has_none` (L324) | ported | `link_on_test` in `test_settle.c`: adapted upstream assertions, plus `renewed`/`turn` |

### `tests/mod.rs`

| Upstream test (attribute line) | Disposition | C coverage / reason |
|---|---|---|
| `the_wildcard_arm_fence_is_declared_at_the_settlement_root` (L133) | covered-by | `FipsSettleStructure` `switches`: no `default:` in core sources (C's fence is `-Wswitch`/`-Werror`, every kind named); planted negative caught. |
| `no_core_source_defines_a_setter_and_the_scan_finds_a_planted_one` (L153) | covered-by | `FipsSettleStructure` `setters`: no public `fips_settle_*_set*`; planted negative caught. |
| `no_core_source_reaches_into_the_model_and_the_scan_finds_a_planted_path` (L182) | covered-by | `FipsSettleStructure` `fences`: no core source or header includes `model/` or `parity.h`; planted negative caught. |
| `no_model_source_reaches_into_the_core_and_the_scan_finds_a_planted_path` (L259) | covered-by | `FipsSettleStructure` `fences`: the model includes no core settle header; planted negative caught. |
| `every_core_and_model_source_file_is_scanned` (L281) | covered-by | `FipsSettleStructure` `classes`/`archive`: every settle file is classified, the production source list is exactly the core set; planted negatives caught. |
| `every_settlement_test_is_named_by_a_switch_or_listed_and_the_scan_finds_a_planted_one` (L316) | not ported | STRUCTURE: scans upstream's Rust test names against the meta-sweep's guard listing; it passes at the pin in the capture run. C's catalog drift check is `generate_settle_faults.py --check`. |
| `every_switch_has_a_row_and_the_scan_finds_a_row_removed` (L384) | covered-by | `generate_settle_faults.py --check` (run by `FipsSettleFaults`): every catalog name has its `SETTLE-FAULTS.md` row and data entry; drift fails. |
| `no_joint_source_defines_a_setter_and_the_scan_finds_a_planted_one` (L434) | not ported | HARNESS: fences the Rust joint harness sources, which C does not port (the harness runs upstream as the oracle); it passes at the pin in the capture run. |
| `no_joint_source_allows_a_wildcard_arm_and_the_scan_finds_a_planted_one` (L458) | not ported | HARNESS: fences the Rust joint harness sources, which C does not port (the harness runs upstream as the oracle); it passes at the pin in the capture run. |
| `the_cores_record_of_where_a_peer_is_is_read_only_for_the_oracles_and_the_scan_finds_a_planted_read` (L538) | not ported | HARNESS: fences the Rust joint harness sources, which C does not port (the harness runs upstream as the oracle); it passes at the pin in the capture run. |
| `no_settlement_test_names_the_retired_rekey_transcription_and_the_scan_finds_a_planted_one` (L593) | covered-by | `FipsSettleStructure` `retired`: no settle source or test names RekeySide; planted negative caught. |

### `tests/oracle.rs`

| Upstream test (attribute line) | Disposition | C coverage / reason |
|---|---|---|
| `right_link_fires_when_both_ends_of_a_crossing_settle_on_the_larger_nodes_dial` (L547) | not ported | HARNESS: checks a settlement-property oracle predicate, which C does not port (it runs upstream as the oracle); it passes at the pin in the capture run; it makes no core or model call. |
| `one_session_fires_on_complementary_indices_with_no_fresh_frame` (L570) | not ported | HARNESS: checks a settlement-property oracle predicate, which C does not port (it runs upstream as the oracle); it passes at the pin in the capture run; it makes no core or model call. |
| `a_crossing_on_the_connection_oriented_transport_with_its_frames_lost_leaves_every_connection_in_use` (L588) | ported | World replay (`FipsDiffSettleWorld*`): 79 core table operations, outputs and state digests compared. |
| `classified_fires_on_a_refusal_the_model_does_not_make` (L624) | not ported | HARNESS: checks a settlement-property oracle predicate, which C does not port (it runs upstream as the oracle); it passes at the pin in the capture run; its 2 model steps are replayed. |
| `a_split_of_another_cause_on_a_shaped_path_is_not_exempt` (L711) | not ported | HARNESS: checks a settlement-property oracle predicate, which C does not port (it runs upstream as the oracle); it passes at the pin in the capture run; it makes no core or model call. |
| `the_split_a_shape_left_is_exempt_after_both_ends_rekey` (L769) | not ported | HARNESS: checks a settlement-property oracle predicate, which C does not port (it runs upstream as the oracle); it passes at the pin in the capture run; it makes no core or model call. |

### `tests/parity.rs`

| Upstream test (attribute line) | Disposition | C coverage / reason |
|---|---|---|
| `a_trace_reads_back_as_it_was_written` (L26) | ported | `test_settle_parity.c` +791 pinned parity parser rows. |
| `a_script_names_no_node_or_transport_it_does_not_hold` (L84) | ported | Native planted-script scans and all46 pinned schedule descriptors. |
| `every_script_has_its_lines_and_every_line_its_script` (L177) | ported | Native missing/duplicate/orphan/settings/restated-field fixtures and C core overrides. |
| `a_core_line_names_a_listed_cause` (L253) | ported | Both named causes and all original bad-cause/empty-field plants; atomic parse failure. |
| `the_named_start_numbers_are_the_settlement_tests_starts` (L297) | covered-by | `fips_settle_parity_named_starts` must equal the pinned `NAMED_STARTS` in the parity vector; the `tests::starts` table upstream compares it with is WORLD infrastructure. |

### `tests/regress.rs`

| Upstream test (attribute line) | Disposition | C coverage / reason |
|---|---|---|
| `after_a_late_second_dial_answered_in_order_both_ends_hold_one_session_larger_dialer` (L97) | ported | World replay (`FipsDiffSettleWorld*`): 51 core table operations, outputs and state digests compared. |
| `after_a_late_second_dial_answered_in_order_both_ends_hold_one_session_smaller_dialer` (L102) | ported | World replay (`FipsDiffSettleWorld*`): 51 core table operations, outputs and state digests compared. |
| `after_a_late_second_dial_answered_in_the_other_order_the_link_dead_timer_and_the_redial_settle_one_session_within_a_heal_larger_dialer` (L158) | ported | World replay (`FipsDiffSettleWorld*`): 60 core table operations and 31 model steps, outputs and state digests compared. |
| `after_a_late_second_dial_answered_in_the_other_order_the_link_dead_timer_and_the_redial_settle_one_session_within_a_heal_smaller_dialer` (L164) | ported | World replay (`FipsDiffSettleWorld*`): 60 core table operations and 31 model steps, outputs and state digests compared. |
| `after_a_dial_on_the_peers_aged_link_the_peer_answers_the_larger_nodes_rekey` (L294) | ported | World replay (`FipsDiffSettleWorld*`): 38 core table operations, outputs and state digests compared. |
| `after_a_dial_on_the_peers_young_link_the_peer_answers_the_larger_nodes_rekey` (L305) | ported | World replay (`FipsDiffSettleWorld*`): 56 core table operations, outputs and state digests compared. |
| `a_removed_peers_link_leaves_no_entry_in_the_address_index` (L381) | ported | World replay (`FipsDiffSettleWorld*`): 19 core table operations and 11 model steps, outputs and state digests compared. |
| `a_crossing_over_two_transports_settles_on_one_session` (L400) | ported | World replay (`FipsDiffSettleWorld*`): 87 core table operations and 75 model steps, outputs and state digests compared. |
| `a_crossing_moves_the_smaller_node_with_a_reset_and_keeps_the_maps` (L406) | ported | World replay (`FipsDiffSettleWorld*`): 85 core table operations and 65 model steps, outputs and state digests compared. |
| `a_stored_answer_whose_send_failed_installs_at_the_resend` (L412) | ported | World replay (`FipsDiffSettleWorld*`): 89 core table operations and 61 model steps, outputs and state digests compared. |
| `a_restart_dial_inside_the_heard_floor_is_judged_on_one_clock` (L428) | ported | World replay (`FipsDiffSettleWorld*`): 81 core table operations and 74 model steps, outputs and state digests compared. |
| `a_replayed_msg1_that_promoted_an_unheard_peering_stays_refused` (L434) | ported | World replay (`FipsDiffSettleWorld*`): 32 core table operations, outputs and state digests compared. |
| `an_own_dial_answered_from_a_restarted_peer_replaces_the_stale_session` (L481) | ported | World replay (`FipsDiffSettleWorld*`): 30 core table operations, outputs and state digests compared. |
| `a_second_restart_inside_the_dampener_interval_is_refused` (L513) | ported | World replay (`FipsDiffSettleWorld*`): 43 core table operations, outputs and state digests compared. |
| `a_deployed_releases_late_second_dial_on_another_transport_leaves_one_session_smaller_dialer` (L631) | ported | World replay (`FipsDiffSettleWorld*`): 30 core table operations, outputs and state digests compared. |
| `a_deployed_releases_late_second_dial_on_another_transport_leaves_one_session_larger_dialer` (L636) | ported | World replay (`FipsDiffSettleWorld*`): 30 core table operations, outputs and state digests compared. |

### `tests/shadow.rs`

| Upstream test (attribute line) | Disposition | C coverage / reason |
|---|---|---|
| `a_msg1_on_a_proven_pair_is_compared_as_on_the_link_and_a_refusal_there_still_reds` (L549) | not ported | HARNESS: checks the shadow comparison of a node with the model, which C does not port (it runs upstream as the oracle); it passes at the pin in the capture run; its 45 model steps are replayed. |
| `a_frame_under_the_drained_session_counts_as_heard_at_the_next_gate` (L622) | not ported | HARNESS: checks the shadow comparison of a node with the model, which C does not port (it runs upstream as the oracle); it passes at the pin in the capture run; its 6 model steps are replayed. |
| `a_redial_over_a_connection_opened_again_is_compared_with_the_address_open` (L680) | not ported | HARNESS: checks the shadow comparison of a node with the model, which C does not port (it runs upstream as the oracle); it passes at the pin in the capture run; its 9 model steps are replayed. |
| `a_deployed_releases_refusal_of_a_redial_is_named_and_a_redialing_nodes_is_a_difference` (L736) | not ported | HARNESS: checks the shadow comparison of a node with the model, which C does not port (it runs upstream as the oracle); it passes at the pin in the capture run; its 12 model steps are replayed. |
| `the_late_dial_resync_closes_what_the_model_closes_when_its_fallback_is_dropped` (L765) | not ported | HARNESS: checks the shadow comparison of a node with the model, which C does not port (it runs upstream as the oracle); it passes at the pin in the capture run; its 6 model steps are replayed. |

### `tests/shapes.rs`

| Upstream test (attribute line) | Disposition | C coverage / reason |
|---|---|---|
| `a_stale_frame_moves_a_late_dialer_back_onto_the_session_its_peer_dropped` (L97) | ported | World replay (`FipsDiffSettleWorld*`): 116 model steps, outputs and state digests compared. |
| `a_late_msg1_from_the_peers_previous_life_is_held_as_a_leg_and_parts_nothing` (L121) | ported | World replay (`FipsDiffSettleWorld*`): 38 model steps, outputs and state digests compared. |
| `a_replayed_msg1_from_the_peers_previous_life_is_held_as_a_leg_and_parts_nothing` (L133) | ported | World replay (`FipsDiffSettleWorld*`): 38 model steps, outputs and state digests compared. |
| `observed_a_restarted_node_installed_from_the_peers_rekey_is_parted_by_its_late_crossing_dial` (L146) | ported | World replay (`FipsDiffSettleWorld*`): 138 model steps, outputs and state digests compared. |
| `each_starts_own_script_shows_only_the_shape_it_carries` (L185) | ported | World replay (`FipsDiffSettleWorld*`): 1097 core table operations and 703 model steps, outputs and state digests compared. |
| `the_late_second_dial_and_the_dial_on_the_aged_link_show_their_shapes_in_the_current_and_deployed_node` (L203) | not ported | LEGACY: checks upstream's Rust model of the deployed `master` (or `maint`) node, a release C does not ship; it makes no core or model call. Deployed 0.5.x interop is qualified through upstream's proto/rekey legacy models (`FipsDiffRekeyLegacy`). |

### `tests/sim.rs`

| Upstream test (attribute line) | Disposition | C coverage / reason |
|---|---|---|
| `seeded_faulty_runs_on_the_connectionless_transport_keep_the_properties_and_heal` (L525) | ported | World replay (`FipsDiffSettleWorld*`): 14746 core table operations and 762882 model steps, outputs and state digests compared. |
| `seeded_faulty_runs_on_the_connection_oriented_transport_keep_the_properties_and_heal` (L530) | ported | World replay (`FipsDiffSettleWorld*`): 17804 core table operations and 1059222 model steps, outputs and state digests compared. |
| `seeded_faulty_runs_on_ble_keep_the_properties_and_heal` (L535) | ported | World replay (`FipsDiffSettleWorld*`): 19260 core table operations and 1168291 model steps, outputs and state digests compared. |
| `seeded_faulty_runs_on_two_transports_keep_the_properties_and_heal` (L540) | ported | World replay (`FipsDiffSettleWorld*`): 15688 core table operations and 826143 model steps, outputs and state digests compared. |
| `seeded_runs_that_reached_a_resynced_difference_keep_the_properties_and_heal` (L558) | ported | World replay (`FipsDiffSettleWorld*`): 1202 core table operations and 77034 model steps, outputs and state digests compared. |
| `seeded_clean_runs_on_every_transport_model_keep_the_properties_and_heal` (L565) | ported | World replay (`FipsDiffSettleWorld*`): 52956 core table operations and 3283123 model steps, outputs and state digests compared. |
| `a_seeded_run_replays_byte_identically_from_its_seed_and_from_its_schedule` (L572) | not ported | HARNESS: checks the simulation's seed and schedule replay, which C does not port (it runs upstream as the oracle); it passes at the pin in the capture run; its 6822 core table operations and 409566 model steps are replayed. |
| `a_planted_failing_run_shrinks_to_its_cause` (L614) | not ported | HARNESS: checks the simulation's shrinker, which C does not port (it runs upstream as the oracle); it passes at the pin in the capture run; its 1195 core table operations are replayed. |

### `tests/table.rs`

| Upstream test (attribute line) | Disposition | C coverage / reason |
|---|---|---|
| `a_restarted_peers_epoch_its_rekey_took_makes_its_msg1_at_that_epoch_a_rekey` (L255) | ported | same-named upstream assertion body in `settle/table_tests.rs`; C table trace replay |
| `a_path_moved_rekeys_the_links_index_entry_to_the_new_pair` (L282) | ported | same-named upstream assertion body in `settle/table_tests.rs`; C table trace replay |
| `a_path_switched_adds_the_new_pair_to_the_index` (L304) | ported | same-named upstream assertion body in `settle/table_tests.rs`; C table trace replay |
| `a_path_released_drops_its_pair_and_closes_unless_in_use_or_kept` (L312) | ported | same-named upstream assertion body in `settle/table_tests.rs`; C table trace replay |
| `a_path_state_change_to_probing_stops_it_counting_as_in_use` (L347) | ported | same-named upstream assertion body in `settle/table_tests.rs`; C table trace replay |
| `a_msg1_from_a_proven_path_is_on_the_link` (L362) | ported | same-named upstream assertion body in `settle/table_tests.rs`; C table trace replay |
| `a_capable_peers_bare_setup_pair_is_off_the_link_in_the_table` (L429) | ported | same-named upstream assertion body in `settle/table_tests.rs`; C table trace replay |
| `a_msg1_from_the_pair_the_core_holds_the_peer_at_with_no_path_there_is_off_the_link` (L464) | ported | same-named upstream assertion body in `settle/table_tests.rs`; C table trace replay |
| `a_msg1_from_a_pair_whose_path_is_probing_is_off_the_link` (L480) | ported | same-named upstream assertion body in `settle/table_tests.rs`; C table trace replay |
| `a_msg1_from_a_setup_pair_the_index_names_another_link_at_is_off_the_link` (L519) | ported | same-named upstream assertion body in `settle/table_tests.rs`; C table trace replay |
| `a_punched_input_opens_a_dial_leg_at_the_punched_pair` (L549) | ported | same-named upstream assertion body in `settle/table_tests.rs`; C table trace replay |
| `a_failed_msg2_send_keeps_the_stored_answer_for_the_resend` (L563) | ported | same-named upstream assertion body in `settle/table_tests.rs`; C table trace replay |
| `an_unsent_dial_resend_is_tried_again_at_the_next_tick_and_not_before` (L580) | ported | same-named upstream assertion body in `settle/table_tests.rs`; C table trace replay |
| `a_failed_dial_resend_is_due_at_the_next_poll_whatever_its_instant` (L627) | ported | same-named upstream assertion body in `settle/table_tests.rs`; C table trace replay |
| `a_send_failure_after_a_dials_last_resend_asks_for_no_more` (L683) | ported | same-named upstream assertion body in `settle/table_tests.rs`; C table trace replay |
| `an_answer_whose_msg2_cannot_be_sent_is_given_up_and_closes_nothing` (L732) | ported | same-named upstream assertion body in `settle/table_tests.rs`; C table trace replay |
| `a_msg1_from_the_address_of_an_unsent_answer_draws_that_answer_whatever_its_bytes` (L757) | ported | same-named upstream assertion body in `settle/table_tests.rs`; C table trace replay |
| `an_orphaned_bundle_removes_the_peer_and_retires_its_link` (L777) | ported | same-named upstream assertion body in `settle/table_tests.rs`; C table trace replay |
| `an_orphaned_bundles_peer_is_retried` (L794) | ported | same-named upstream assertion body in `settle/table_tests.rs`; C table trace replay |
| `a_restarted_or_replaced_peer_is_retried_in_each_of_the_three_ways` (L812) | ported | same-named upstream assertion body in `settle/table_tests.rs`; C table trace replay |
| `an_orphaned_peer_closes_its_bundles_paths_and_not_a_setup_pair_released_to_keep` (L875) | ported | same-named upstream assertion body in `settle/table_tests.rs`; C table trace replay |
| `a_teardown_of_a_capable_link_closes_each_path_but_the_one_the_peer_sends_on` (L927) | ported | same-named upstream assertion body in `settle/table_tests.rs`; C table trace replay |
| `a_link_not_known_capable_keeps_its_other_paths_at_an_operator_disconnect` (L954) | ported | same-named upstream assertion body in `settle/table_tests.rs`; C table trace replay |
| `a_link_not_known_capable_keeps_its_other_paths_at_a_move` (L968) | ported | same-named upstream assertion body in `settle/table_tests.rs`; C table trace replay |
| `an_operator_disconnect_closes_the_peers_pair_though_a_dial_uses_it` (L1006) | ported | same-named upstream assertion body in `settle/table_tests.rs`; C table trace replay |
| `a_msg1_past_the_admission_cap_is_rejected_and_holds_no_leg` (L1026) | ported | same-named upstream assertion body in `settle/table_tests.rs`; C table trace replay |
| `a_crossing_moves_the_smaller_node_and_retires_the_inbound_link` (L1078) | ported | same-named upstream assertion body in `settle/table_tests.rs`; C table trace replay |
| `a_crossing_decided_by_the_tie_break_alone_moves_the_smaller_node_onto_its_dial` (L1096) | ported | same-named upstream assertion body in `settle/table_tests.rs`; C table trace replay |
| `a_second_dial_to_a_peer_held_on_this_nodes_own_dial_moves_the_peer_onto_it` (L1116) | ported | same-named upstream assertion body in `settle/table_tests.rs`; C table trace replay |
| `a_move_onto_this_nodes_own_dial_makes_the_peering_heard` (L1143) | ported | same-named upstream assertion body in `settle/table_tests.rs`; C table trace replay |
| `a_frame_moves_the_instant_of_the_peerings_last_frame` (L1160) | ported | same-named upstream assertion body in `settle/table_tests.rs`; C table trace replay |
| `a_move_onto_a_dial_answered_from_the_peers_other_pair_keeps_that_pair_open` (L1188) | ported | same-named upstream assertion body in `settle/table_tests.rs`; C table trace replay |
| `a_move_onto_a_dial_answered_from_the_peers_other_pair_closes_the_dials_own_connection` (L1210) | ported | same-named upstream assertion body in `settle/table_tests.rs`; C table trace replay |
| `a_move_that_makes_the_peering_heard_forgets_its_replay_memory_and_keeps_its_silent_sessions` (L1236) | ported | same-named upstream assertion body in `settle/table_tests.rs`; C table trace replay |
| `a_frame_on_a_peering_heard_from_its_install_keeps_the_replay_memory_and_forgets_the_silent_sessions` (L1286) | ported | same-named upstream assertion body in `settle/table_tests.rs`; C table trace replay |
| `an_own_dials_session_that_ends_before_the_peers_first_frame_counts_as_a_silent_session` (L1335) | ported | same-named upstream assertion body in `settle/table_tests.rs`; C table trace replay |
| `a_late_second_dial_in_order_retires_the_link_moved_off` (L1378) | ported | same-named upstream assertion body in `settle/table_tests.rs`; C table trace replay |
| `a_move_resets_peer_data` (L1406) | ported | same-named upstream assertion body in `settle/table_tests.rs`; C table trace replay |
| `the_table_and_the_record_read_the_mirror_the_same_way` (L1435) | ported | same-named upstream assertion body in `settle/table_tests.rs`; C table trace replay |
| `a_connecting_dials_pair_is_in_use_before_its_msg1_and_a_failed_connect_retires_it_with_no_lease` (L1500) | ported | same-named upstream assertion body in `settle/table_tests.rs`; C table trace replay |
| `a_dial_given_up_while_connecting_closes_nothing` (L1532) | ported | same-named upstream assertion body in `settle/table_tests.rs`; C table trace replay |
| `a_dial_after_its_connect_starts_its_leg_on_the_link_the_connect_opened` (L1557) | ported | same-named upstream assertion body in `settle/table_tests.rs`; C table trace replay |
| `a_move_onto_a_later_dial_to_a_peer_held_on_the_link_it_dialled_ends_the_pin` (L1628) | ported | same-named upstream assertion body in `settle/table_tests.rs`; C table trace replay |
| `a_move_onto_a_dial_made_before_the_peer_was_held_keeps_the_pin` (L1649) | ported | same-named upstream assertion body in `settle/table_tests.rs`; C table trace replay |
| `a_second_dial_made_before_the_peer_was_held_and_answered_after_a_crossing_ends_the_pin` (L1670) | ported | same-named upstream assertion body in `settle/table_tests.rs`; C table trace replay |
| `a_refused_msg1_asks_for_no_answer` (L1730) | ported | same-named upstream assertion body in `settle/table_tests.rs`; C table trace replay |
| `a_rekey_msg1_asks_for_no_answer` (L1751) | ported | same-named upstream assertion body in `settle/table_tests.rs`; C table trace replay |
| `an_abandoned_answer_frees_its_link_and_takes_no_lease` (L1770) | ported | same-named upstream assertion body in `settle/table_tests.rs`; C table trace replay |
| `a_restarts_teardown_comes_at_its_legs_first_frame_after_its_answer_is_asked_for` (L1805) | ported | `test_settle_table.c`: same-named adapted upstream test through the `FIPS_TEST_HOOKS` `hold_answer`/`move_answer` hooks; no C handshake flow reaches `Ops`. |
| `a_msg1_from_a_new_identity_at_the_peer_cap_is_refused_before_any_answer` (L1873) | ported | same-named upstream assertion body in `settle/table_tests.rs`; C table trace replay |
| `a_replacement_for_an_identity_not_held_at_the_peer_cap_is_refused_before_any_answer` (L1888) | ported | same-named upstream assertion body in `settle/table_tests.rs`; C table trace replay |
| `a_held_identity_at_the_peer_cap_restarts_as_before` (L1907) | ported | same-named upstream assertion body in `settle/table_tests.rs`; C table trace replay |
| `a_dial_completing_to_a_new_identity_at_the_peer_cap_is_not_installed` (L1946) | ported | same-named upstream assertion body in `settle/table_tests.rs`; C table trace replay |
| `an_answer_sent_to_a_new_identity_once_the_peer_cap_filled_is_not_installed` (L1978) | ported | same-named upstream assertion body in `settle/table_tests.rs`; C table trace replay |
| `a_zero_peer_cap_admits_any_number` (L2011) | ported | same-named upstream assertion body in `settle/table_tests.rs`; C table trace replay |
| `a_switch_moves_the_held_record_to_the_new_active_path_in_the_table` (L2020) | ported | same-named upstream assertion body in `settle/table_tests.rs`; C table trace replay |
| `a_frame_from_another_transport_moves_nothing_in_the_core` (L2061) | ported | same-named upstream assertion body in `settle/table_tests.rs`; C table trace replay |
| `a_one_path_roam_moves_the_cores_record_and_resets_once` (L2090) | ported | same-named upstream assertion body in `settle/table_tests.rs`; C table trace replay |
| `a_path_the_bundle_followed_moves_the_cores_record_and_resets_nothing` (L2122) | ported | same-named upstream assertion body in `settle/table_tests.rs`; C table trace replay |
| `a_switch_to_an_acknowledged_path_leaves_it_acknowledged` (L2161) | ported | same-named upstream assertion body in `settle/table_tests.rs`; C table trace replay |
| `a_redial_opens_a_leg_and_leaves_the_held_peer` (L2224) | ported | same-named upstream assertion body in `settle/table_tests.rs`; C table trace replay |
| `a_msg1_from_the_address_of_a_sent_answer_is_read_unless_it_is_the_msg1_answered` (L2238) | ported | same-named upstream assertion body in `settle/table_tests.rs`; C table trace replay |
| `a_frame_under_a_sent_redial_leg_replaces_the_held_peer_for_redial` (L2263) | ported | same-named upstream assertion body in `settle/table_tests.rs`; C table trace replay |
| `a_redial_leg_reaped_at_its_deadline_leaves_the_held_peer` (L2310) | ported | same-named upstream assertion body in `settle/table_tests.rs`; C table trace replay |
| `a_redial_leg_whose_peer_is_gone_installs_at_its_send_and_is_no_longer_a_redial` (L2338) | ported | same-named upstream assertion body in `settle/table_tests.rs`; C table trace replay |
| `one_redial_leg_per_identity` (L2364) | ported | same-named upstream assertion body in `settle/table_tests.rs`; C table trace replay |
| `the_redial_memory_refuses_a_seen_ephemeral` (L2399) | ported | same-named upstream assertion body in `settle/table_tests.rs`; C table trace replay |
| `a_reap_of_one_leg_reaps_only_that_leg_and_only_from_its_deadline` (L2426) | ported | same-named upstream assertion body in `settle/table_tests.rs`; C table trace replay |
| `a_second_redial_within_the_unheard_floor_of_the_first_is_held_back` (L2460) | ported | same-named upstream assertion body in `settle/table_tests.rs`; C table trace replay |
| `a_redial_within_the_dampener_of_a_swap_is_refused` (L2487) | ported | same-named upstream assertion body in `settle/table_tests.rs`; C table trace replay |
| `a_redials_answer_leaves_the_held_peer_until_a_frame_proves_it` (L2529) | ported | same-named upstream assertion body in `settle/table_tests.rs`; C table trace replay |
| `a_pending_redials_leg_is_reaped_at_its_deadline` (L2550) | ported | same-named upstream assertion body in `settle/table_tests.rs`; C table trace replay |
| `a_redials_leg_installed_at_its_send_is_no_longer_a_pending_redial` (L2566) | ported | same-named upstream assertion body in `settle/table_tests.rs`; C table trace replay |
| `a_redial_abandoned_after_its_acl_passed_is_noted_in_the_redial_memory` (L2592) | ported | same-named upstream assertion body in `settle/table_tests.rs`; C table trace replay |
| `a_peer_a_redials_swap_replaces_is_retried` (L2638) | ported | same-named upstream assertion body in `settle/table_tests.rs`; C table trace replay |
| `a_redials_swap_installs_the_peer_unheard_and_its_frames_heard_hears_it` (L2660) | ported | same-named upstream assertion body in `settle/table_tests.rs`; C table trace replay |
| `an_operator_disconnect_abandons_the_peers_pending_redial` (L2701) | ported | same-named upstream assertion body in `settle/table_tests.rs`; C table trace replay |
| `a_redials_answer_given_up_as_unsendable_is_no_longer_a_pending_redial` (L2734) | ported | same-named upstream assertion body in `settle/table_tests.rs`; C table trace replay |
| `an_adopted_answer_on_the_msg1s_connection_turns_a_dialed_link_inbound` (L2775) | ported | `test_settle_table.c`: same-named adapted upstream test through the `FIPS_TEST_HOOKS` `hold_answer`/`move_answer` hooks; no C handshake flow reaches `Ops`. |
| `an_adopted_answer_on_a_link_the_peer_set_up_or_for_no_held_peer_changes_nothing` (L2798) | ported | `test_settle_table.c`: same-named adapted upstream test through the `FIPS_TEST_HOOKS` `hold_answer`/`move_answer` hooks; no C handshake flow reaches `Ops`. |
| `holding_a_peer_on_its_link_with_an_answers_session_installs_the_answers_lease_there_and_retires_the_answers_link` (L2851) | ported | `test_settle_table.c`: same-named adapted upstream test through the `FIPS_TEST_HOOKS` `hold_answer`/`move_answer` hooks; no C handshake flow reaches `Ops`. |
| `holding_a_peer_on_a_link_known_capable_leaves_its_record_not_capable_as_the_renewed_bundle_is` (L2895) | ported | `test_settle_table.c`: same-named adapted upstream test through the `FIPS_TEST_HOOKS` `hold_answer`/`move_answer` hooks; no C handshake flow reaches `Ops`. |
| `holding_a_peer_on_its_link_with_an_answers_session_rebuilds_from_the_carry_as_responder` (L2931) | ported | `test_settle_table.c`: same-named adapted upstream test through the `FIPS_TEST_HOOKS` `hold_answer`/`move_answer` hooks; no C handshake flow reaches `Ops`. |
| `holding_a_peer_not_held_frees_the_answers_lease_and_retires_its_link` (L2951) | ported | `test_settle_table.c`: same-named adapted upstream test through the `FIPS_TEST_HOOKS` `hold_answer`/`move_answer` hooks; no C handshake flow reaches `Ops`. |
| `moving_a_peer_onto_an_answers_link_installs_the_answers_lease_there_and_retires_the_link_it_held` (L2977) | ported | `test_settle_table.c`: same-named adapted upstream test through the `FIPS_TEST_HOOKS` `hold_answer`/`move_answer` hooks; no C handshake flow reaches `Ops`. |
| `moving_a_peer_onto_an_answers_link_keeps_whether_it_was_heard_its_install_instant_and_its_last_frame` (L3028) | ported | `test_settle_table.c`: same-named adapted upstream test through the `FIPS_TEST_HOOKS` `hold_answer`/`move_answer` hooks; no C handshake flow reaches `Ops`. |
| `moving_a_peer_not_held_frees_the_answers_lease_and_retires_its_link` (L3060) | ported | `test_settle_table.c`: same-named adapted upstream test through the `FIPS_TEST_HOOKS` `hold_answer`/`move_answer` hooks; no C handshake flow reaches `Ops`. |
| `a_redial_proven_at_the_held_pair_from_another_transport_moves_the_held_link_onto_its_session` (L3146) | ported | `test_settle_table.c`: same-named adapted upstream test through the `FIPS_TEST_HOOKS` `hold_answer`/`move_answer` hooks; no C handshake flow reaches `Ops`. |
| `a_redial_proven_at_the_held_pair_from_another_transport_rebuilds_from_the_carry_with_the_legs_lease` (L3193) | ported | `test_settle_table.c`: same-named adapted upstream test through the `FIPS_TEST_HOOKS` `hold_answer`/`move_answer` hooks; no C handshake flow reaches `Ops`. |
| `a_redial_proven_at_the_legs_own_pair_replaces_the_peering` (L3228) | ported | `test_settle_table.c`: same-named adapted upstream test through the `FIPS_TEST_HOOKS` `hold_answer`/`move_answer` hooks; no C handshake flow reaches `Ops`. |
| `a_redial_proven_at_a_counting_path_of_the_held_link_on_the_legs_transport_replaces_the_peering` (L3252) | ported | `test_settle_table.c`: same-named adapted upstream test through the `FIPS_TEST_HOOKS` `hold_answer`/`move_answer` hooks; no C handshake flow reaches `Ops`. |
| `a_redial_proven_at_a_third_transports_pair_not_of_the_held_link_replaces_the_peering` (L3292) | ported | `test_settle_table.c`: same-named adapted upstream test through the `FIPS_TEST_HOOKS` `hold_answer`/`move_answer` hooks; no C handshake flow reaches `Ops`. |
| `a_redial_msg1_sent_again_after_an_adoption_is_refused_and_opens_no_redial` (L3316) | ported | `test_settle_table.c`: same-named adapted upstream test through the `FIPS_TEST_HOOKS` `hold_answer`/`move_answer` hooks; no C handshake flow reaches `Ops`. |
| `a_redial_within_the_dampener_of_an_adoption_is_refused` (L3356) | ported | `test_settle_table.c`: same-named adapted upstream test through the `FIPS_TEST_HOOKS` `hold_answer`/`move_answer` hooks; no C handshake flow reaches `Ops`. |
| `crossed_redials_settle_both_nodes_on_the_smaller_nodes_dial_at_the_legs_first_frames` (L3522) | ported | `test_settle_table.c`: same-named adapted upstream test through the `FIPS_TEST_HOOKS` `hold_answer`/`move_answer` hooks; no C handshake flow reaches `Ops`. |
| `a_late_frame_under_a_crossed_leg_the_tie_break_retired_changes_nothing` (L3558) | ported | `test_settle_table.c`: same-named adapted upstream test through the `FIPS_TEST_HOOKS` `hold_answer`/`move_answer` hooks; no C handshake flow reaches `Ops`. |
| `a_redial_answered_after_the_smaller_node_moved_onto_its_dial_leaves_the_pair_on_one_dial` (L3584) | ported | `test_settle_table.c`: same-named adapted upstream test through the `FIPS_TEST_HOOKS` `hold_answer`/`move_answer` hooks; no C handshake flow reaches `Ops`. |
| `a_redial_answered_after_a_frame_on_the_moved_onto_dial_is_swapped_in_at_its_first_frame` (L3661) | ported | `test_settle_table.c`: same-named adapted upstream test through the `FIPS_TEST_HOOKS` `hold_answer`/`move_answer` hooks; no C handshake flow reaches `Ops`. |
| `a_redial_answered_a_handshake_timeout_after_the_move_is_swapped_in_at_its_first_frame` (L3685) | ported | `test_settle_table.c`: same-named adapted upstream test through the `FIPS_TEST_HOOKS` `hold_answer`/`move_answer` hooks; no C handshake flow reaches `Ops`. |
| `a_redial_answered_inside_the_crossing_window_is_retired_at_its_first_frame` (L3698) | ported | `test_settle_table.c`: same-named adapted upstream test through the `FIPS_TEST_HOOKS` `hold_answer`/`move_answer` hooks; no C handshake flow reaches `Ops`. |
| `crossed_redials_where_the_larger_adopts_its_leg_before_its_msg2_end_on_one_dial` (L3717) | ported | `test_settle_table.c`: same-named adapted upstream test through the `FIPS_TEST_HOOKS` `hold_answer`/`move_answer` hooks; no C handshake flow reaches `Ops`. |
| `a_redial_answered_after_the_smaller_moved_where_the_larger_adopts_its_leg_before_its_msg2_ends_on_one_dial` (L3795) | ported | `test_settle_table.c`: same-named adapted upstream test through the `FIPS_TEST_HOOKS` `hold_answer`/`move_answer` hooks; no C handshake flow reaches `Ops`. |
| `a_restart_leg_answered_inside_the_crossing_window_is_installed_at_its_first_frame` (L3829) | ported | `test_settle_table.c`: same-named adapted upstream test through the `FIPS_TEST_HOOKS` `hold_answer`/`move_answer` hooks; no C handshake flow reaches `Ops`. |
| `a_restart_leg_pending_at_the_move_is_installed_at_its_first_frame` (L3856) | ported | `test_settle_table.c`: same-named adapted upstream test through the `FIPS_TEST_HOOKS` `hold_answer`/`move_answer` hooks; no C handshake flow reaches `Ops`. |
| `a_restart_leg_crossing_the_larger_nodes_own_dial_replaces_the_peering_at_the_dials_msg2` (L4014) | ported | `test_settle_table.c`: same-named adapted upstream test through the `FIPS_TEST_HOOKS` `hold_answer`/`move_answer` hooks; no C handshake flow reaches `Ops`. |
| `a_restart_leg_crossing_the_smaller_nodes_own_dial_is_given_up_and_the_dial_kept` (L4068) | ported | `test_settle_table.c`: same-named adapted upstream test through the `FIPS_TEST_HOOKS` `hold_answer`/`move_answer` hooks; no C handshake flow reaches `Ops`. |
| `a_restart_leg_at_another_epoch_than_the_larger_nodes_dial_msg2_is_not_taken` (L4191) | ported | `test_settle_table.c`: same-named adapted upstream test through the `FIPS_TEST_HOOKS` `hold_answer`/`move_answer` hooks; no C handshake flow reaches `Ops`. |
| `a_restart_leg_whose_msg2_was_not_sent_is_not_taken_by_the_larger_nodes_dial_msg2` (L4204) | ported | `test_settle_table.c`: same-named adapted upstream test through the `FIPS_TEST_HOOKS` `hold_answer`/`move_answer` hooks; no C handshake flow reaches `Ops`. |
| `a_restart_within_the_unheard_floor_of_a_pending_redial_is_refused_and_one_past_it_replaces_the_redial` (L4218) | ported | `test_settle_table.c`: same-named adapted upstream test through the `FIPS_TEST_HOOKS` `hold_answer`/`move_answer` hooks; no C handshake flow reaches `Ops`. |
| `a_restart_held_as_a_leg_stamps_the_dampener_at_its_first_frame_not_at_its_msg1` (L4290) | ported | `test_settle_table.c`: same-named adapted upstream test through the `FIPS_TEST_HOOKS` `hold_answer`/`move_answer` hooks; no C handshake flow reaches `Ops`. |
| `the_fourth_split_redial_proof_is_not_swapped_and_the_peer_is_removed_and_its_leg_and_dials_retired` (L4377) | ported | `test_settle_table.c`: same-named adapted upstream test through the `FIPS_TEST_HOOKS` `hold_answer`/`move_answer` hooks; no C handshake flow reaches `Ops`. |
| `a_redial_proof_whose_swap_cannot_run_records_no_chain_instant` (L4441) | ported | `test_settle_table.c`: same-named adapted upstream test through the `FIPS_TEST_HOOKS` `hold_answer`/`move_answer` hooks; no C handshake flow reaches `Ops`. |
| `redials_proven_on_the_held_link_from_another_transport_never_bar` (L4473) | ported | `test_settle_table.c`: same-named adapted upstream test through the `FIPS_TEST_HOOKS` `hold_answer`/`move_answer` hooks; no C handshake flow reaches `Ops`. |
| `an_adoption_between_split_redial_swaps_ends_the_chain_so_two_more_do_not_bar` (L4507) | ported | `test_settle_table.c`: same-named adapted upstream test through the `FIPS_TEST_HOOKS` `hold_answer`/`move_answer` hooks; no C handshake flow reaches `Ops`. |
| `restart_leg_swaps_never_extend_a_chain` (L4563) | ported | `test_settle_table.c`: same-named adapted upstream test through the `FIPS_TEST_HOOKS` `hold_answer`/`move_answer` hooks; no C handshake flow reaches `Ops`. |
| `a_barred_identitys_msg1_is_refused_before_any_ask` (L4602) | ported | `test_settle_table.c`: same-named adapted upstream test through the `FIPS_TEST_HOOKS` `hold_answer`/`move_answer` hooks; no C handshake flow reaches `Ops`. |
| `a_dial_msg2_from_a_barred_identity_is_refused_and_its_leg_abandoned` (L4620) | ported | `test_settle_table.c`: same-named adapted upstream test through the `FIPS_TEST_HOOKS` `hold_answer`/`move_answer` hooks; no C handshake flow reaches `Ops`. |
| `connecting_to_a_barred_identity_is_refused_and_opens_no_link` (L4651) | ported | `test_settle_table.c`: same-named adapted upstream test through the `FIPS_TEST_HOOKS` `hold_answer`/`move_answer` hooks; no C handshake flow reaches `Ops`. |
| `the_unbar_input_clears_a_bar` (L4677) | ported | `test_settle_table.c`: same-named adapted upstream test through the `FIPS_TEST_HOOKS` `hold_answer`/`move_answer` hooks; no C handshake flow reaches `Ops`. |
| `a_crossed_redial_leg_that_yields_extends_no_chain` (L4694) | ported | `test_settle_table.c`: same-named adapted upstream test through the `FIPS_TEST_HOOKS` `hold_answer`/`move_answer` hooks; no C handshake flow reaches `Ops`. |
| `the_sixth_alternating_redial_proof_is_not_swapped_and_the_peer_is_removed_and_barred_as_alternating` (L4808) | ported | `test_settle_table.c`: same-named adapted upstream test through the `FIPS_TEST_HOOKS` `hold_answer`/`move_answer` hooks; no C handshake flow reaches `Ops`. |
| `redial_swaps_on_the_held_transport_from_new_addresses_never_alternate` (L4839) | ported | `test_settle_table.c`: same-named adapted upstream test through the `FIPS_TEST_HOOKS` `hold_answer`/`move_answer` hooks; no C handshake flow reaches `Ops`. |
| `a_redial_swap_on_the_held_transport_between_alternating_ones_restarts_the_count` (L4858) | ported | `test_settle_table.c`: same-named adapted upstream test through the `FIPS_TEST_HOOKS` `hold_answer`/`move_answer` hooks; no C handshake flow reaches `Ops`. |
| `an_adoption_between_alternating_redial_swaps_ends_the_chain_so_five_more_do_not_bar` (L4888) | ported | `test_settle_table.c`: same-named adapted upstream test through the `FIPS_TEST_HOOKS` `hold_answer`/`move_answer` hooks; no C handshake flow reaches `Ops`. |
| `a_proof_that_trips_both_rules_is_refused_as_a_split_loop_and_one_bar_clears_both_chains` (L4936) | ported | `test_settle_table.c`: same-named adapted upstream test through the `FIPS_TEST_HOOKS` `hold_answer`/`move_answer` hooks; no C handshake flow reaches `Ops`. |
| `restart_leg_swaps_never_extend_an_alternating_chain` (L4988) | ported | `test_settle_table.c`: same-named adapted upstream test through the `FIPS_TEST_HOOKS` `hold_answer`/`move_answer` hooks; no C handshake flow reaches `Ops`. |
| `an_own_dial_move_between_redial_swaps_from_one_transport_makes_each_swap_alternate_and_the_sixth_bars` (L5071) | ported | `test_settle_table.c`: same-named adapted upstream test through the `FIPS_TEST_HOOKS` `hold_answer`/`move_answer` hooks; no C handshake flow reaches `Ops`. |
| `a_removal_and_reinstall_between_alternating_redial_swaps_does_not_restart_the_count` (L5100) | ported | `test_settle_table.c`: same-named adapted upstream test through the `FIPS_TEST_HOOKS` `hold_answer`/`move_answer` hooks; no C handshake flow reaches `Ops`. |
| `redial_swaps_from_a_transport_the_held_link_keeps_a_live_path_on_never_alternate_after_a_switch_away_from_it` (L5187) | ported | `test_settle_table.c`: same-named adapted upstream test through the `FIPS_TEST_HOOKS` `hold_answer`/`move_answer` hooks; no C handshake flow reaches `Ops`. |
| `a_redial_from_a_transport_the_held_link_holds_only_a_probing_path_on_alternates` (L5220) | ported | `test_settle_table.c`: same-named adapted upstream test through the `FIPS_TEST_HOOKS` `hold_answer`/`move_answer` hooks; no C handshake flow reaches `Ops`. |
| `alternating_redial_swaps_with_gaps_up_to_seven_minutes_bar_at_the_sixth` (L5257) | ported | `test_settle_table.c`: same-named adapted upstream test through the `FIPS_TEST_HOOKS` `hold_answer`/`move_answer` hooks; no C handshake flow reaches `Ops`. |

### `tests/world.rs`

| Upstream test (attribute line) | Disposition | C coverage / reason |
|---|---|---|
| `a_frame_opens_only_under_a_session_the_receiver_holds` (L1504) | not ported | HARNESS: checks upstream's deterministic world and transports, which C does not port (it runs upstream as the oracle); it passes at the pin in the capture run; it makes no core or model call. |
| `two_orders_of_commuting_sends_reach_one_key` (L1582) | not ported | HARNESS: checks upstream's deterministic world and transports, which C does not port (it runs upstream as the oracle); it passes at the pin in the capture run; it makes no core or model call. |
| `a_party_holding_a_session_sends_a_heartbeat_at_each_heartbeat_wake` (L1598) | not ported | HARNESS: checks upstream's deterministic world and transports, which C does not port (it runs upstream as the oracle); it passes at the pin in the capture run; its 13 model steps are replayed. |
| `a_connection_oriented_reply_goes_on_the_arrival_connection` (L1625) | not ported | HARNESS: checks upstream's deterministic world and transports, which C does not port (it runs upstream as the oracle); it passes at the pin in the capture run; its 2 model steps are replayed. |
| `an_eof_reaches_the_far_end` (L1658) | not ported | HARNESS: checks upstream's deterministic world and transports, which C does not port (it runs upstream as the oracle); it passes at the pin in the capture run; its 9 model steps are replayed. |
| `a_ble_link_holds_one_connection_per_pair` (L1683) | not ported | HARNESS: checks upstream's deterministic world and transports, which C does not port (it runs upstream as the oracle); it passes at the pin in the capture run; its 2 model steps are replayed. |
| `a_dial_inside_the_connect_window_sends_nothing_until_it_connects` (L1703) | not ported | HARNESS: checks upstream's deterministic world and transports, which C does not port (it runs upstream as the oracle); it passes at the pin in the capture run; its 1 model steps are replayed. |
| `what_is_in_flight_is_lost_when_the_clock_moves_and_when_its_receiver_restarts` (L1728) | not ported | HARNESS: checks upstream's deterministic world and transports, which C does not port (it runs upstream as the oracle); it passes at the pin in the capture run; its 2 model steps are replayed. |
| `a_dialer_inside_its_connect_window_is_told_when_the_acceptor_restarts` (L1759) | not ported | HARNESS: checks upstream's deterministic world and transports, which C does not port (it runs upstream as the oracle); it passes at the pin in the capture run; it makes no core or model call. |
| `an_inbound_connection_whose_msg1_was_refused_is_closed_at_the_handshake_timeout` (L1783) | not ported | HARNESS: checks upstream's deterministic world and transports, which C does not port (it runs upstream as the oracle); it passes at the pin in the capture run; its 12 model steps are replayed. |
| `a_replacement_of_an_unheard_peering_over_another_connection_closes_the_replaced_links_connection` (L1835) | not ported | HARNESS: checks upstream's deterministic world and transports, which C does not port (it runs upstream as the oracle); it passes at the pin in the capture run; its 17 core table operations and 3 model steps are replayed. |
