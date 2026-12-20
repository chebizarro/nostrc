# Investigation: Beads backlog triage (647 active issues)

## Summary
All 647 active beads were classified and checked against code, git and `bd show`. **92 are candidates to close after review, with no engineering needed**: 35 stale/superseded (20 high-confidence), 54 duplicates (22 of them pointing at an already-closed keeper) and 3 empty epics. **183 are quick fixes** (69 high-confidence, mostly P2/P3). **273 are high-effort**, 78 of which are "ceremony": independent reviews, lab acceptance, owner sign-off and soak tests that need an owner decision or evidence, not code. **99 are unknown**, many of them unreproduced sanitizer or parallel-load flakes.

The backlog grows because intake has run at ≈700/month since September, against 375–529 closures. Plan decomposition (668 beads) and follow-ups filed during other work (178, the lowest close rate at 58%) are the largest identifiable channels. Closure is slowed by real remaining work, by acceptance gates that bundle shipped code with installed/lab evidence, and by reconciliation debt (duplicates, stale claims, beads waiting on merges that already happened). Previous waves bulk-closed beads without changing intake or how completion is defined, so the count refilled.

## Symptoms
- 647 active beads (572 open, 72 in_progress, 2 blocked, 1 deferred) out of 2,248 total; several reduction waves have not shrunk it.
- All 647 active beads have `created_by=Biz` (agent sessions run under the owner's identity).
- 68 of 72 `in_progress` beads have not been updated in >14 days (oldest: 205 days).

## Background / Prior Research

### Tracker flow (from `bd list --all --json`, computed 2026-11-21)
| Month | Created | Closed |
|---|---|---|
| 2026-04 | 29 | 27 |
| 2026-05 | 48 | 45 |
| 2026-07 | 109 | 100 |
| 2026-08 | 119 | 116 |
| 2026-09 | 694 | 375 |
| 2026-10 | 709 | 529 |
| 2026-11 (to 21st) | 540 | 409 |

From September, ~6x more beads were being created each month, and closures did not keep pace: net +~130 to +320 per month.
Active-issue age quantiles (days since created): p25=25, p50=50, p75=53, p95=61. Most of the backlog is under two months old.

### Method
1. Structural pre-pass (Python over `bd list --all --json`): parent/child closure state, idle days, title-similarity pairs.
2. Jev (TypeSafe System One, `jev-latest`) typed judgments per issue: `effort` (score 0-3), `concrete` / `process` / `superseded_hint` (noul), `dup` (choice over 8 TF-IDF nearest neighbours drawn from active plus issues closed in the last 120 days, excluding parent/child relatives). 647 requests, 732k input tokens, ~$0.03, 0 errors.
3. Draft buckets and per-area slices → `beads-triage-2026-11-21/slices/*.jsonl` (each row carries its `draft_bucket`, `draft_why` and scores; the separate `draft-buckets.csv` held the same rows and was not retained).
4. Ten read-only explore sub-agents (one per area slice, 22–85 issues each) verified every issue against code, git and `bd show` per `beads-triage-2026-11-21/BRIEF.md`. Raw per-slice TSVs are in `beads-triage-2026-11-21/results/`.
5. Mechanical corrections on merge (`adjustments` column): structural child state overrides the agents' epic calls (dotted-ID children included); "duplicate" rows whose own evidence said *related-but-different* → `unknown`/`possible-overlap`; reciprocal duplicate pairs → older bead kept; non-epic parents with all children closed but their own residual scope → kept as work, tagged `all-children-closed`.
6. **Final classification: `beads-triage-2026-11-21/final-buckets.csv`** (647 rows: bucket, confidence, keeper, tags, evidence, adjustments).

### Draft (Jev + structure, unverified)
| Bucket | Count |
|---|---|
| unknown | 269 |
| duplicate | 128 |
| high_effort | 94 |
| stale_superseded | 81 |
| quick_fix | 66 |
| empty_epic | 9 |

Jev rated 73 issues >=0.7 on "process/ceremony work" (audits, qualification matrices, sign-offs, test-drives).

## Investigator Findings

### Final buckets (verified)
| Bucket | Count | High-conf | Draft (Jev only) |
|---|---|---|---|
| high_effort | 273 | 171 | 94 |
| quick_fix | 183 | 69 | 66 |
| unknown | 99 | 2 | 269 |
| duplicate | 54 | 45 | 128 |
| stale_superseded | 35 | 20 | 81 |
| empty_epic | 3 | 3 | 9 |

Cross-cutting tags: `ceremony` 89 (78 of them high_effort), `stale-claim` (in_progress, idle >30 d) 52, `cites-landed-commits` 97 (live-bucket issues whose cited commits are all on master; check these before starting work), `all-children-closed` 5, `possible-overlap` 4.

How the draft held up: Jev over-called duplicates by about 2.4x (128 → 54), because the agents rejected "same area, same review provenance" matches. It under-called work: most "unknown" drafts were concrete medium-effort items once an agent looked. Jev's effort/process signals did agree with the agents' high_effort/ceremony calls.

### Verified spot-checks (by the coordinator)
- `marmot-track-b` was merged to master on 2026-07-08 (`95726e6e6`, ancestor of master). Six beads still `in_progress` since July and "awaiting merge" (`nostrc-bzd`, `gaz`, `yvh`, `xmc`, `acn`, `tg1`) are therefore stale.
- `nostrc-14d` cites `b171bda1` as the implementation, but that commit is not reachable from any ref; the note says "not pushed yet" pending Gas Town review, which is now deprecated. Work recorded only in a bead note was lost.
- Quick-fix claims confirmed in source: `apps/grotto/packaging/macos/create-dmg.sh:56` still `DMG_NAME="GnostrSigner"` (u6v55.78); `tests/test_connection_idle_writable.c:48` fixed `TEST_PORT 48731` (9twl); `libnostr/src/utils.c` lowercases the whole URL (zny5); `gnome/nostr-homed/src/porthome/nh_porthome_sandbox.c:27` unconditional `<sys/prctl.h>` (x7xgw); `signet/src/relay_pool.c` callback frees JSON/id but not the event (ir3r9).
- `nostrc-18uxi` (AGENTS.md `bd sync` mandate) is stale: the current AGENTS.md has no `bd sync` instruction.

### Slice observations (condensed from the 10 agents)
- **groundhog (217)**: dense clusters of W16–W20 review nits and parallel-CTest flakes. The real duplicates are mostly the same flake filed again after a fix (keepers often closed: `qp24.89`, `qp24.92`, `ic36`, `r27qo`, `pphoc`). Several terse "review note #3" beads cannot be verified without reopening the original review (`qc4s`, `k3pb`, `lkn7`, `ctks`).
- **libnostr (85)**: mostly real, locatable defects (`relay.c`, `utils.c`, `context.c`, pkg-config). Duplicates come in reciprocal pairs filed twice (`an3m`/`jyi3`, `dm6d`/`7xnt`, `wdlz`/`qp24.4.11`).
- **login-samba (53)**: the A–E samba-login epic tree is all high_effort, and 15 of its beads are ceremony (independent reviews, joined-AD lab, GDM lab, go/no-go). The implementation has largely landed. What remains is installed-system evidence the agents cannot produce.
- **signet-fips (63)**: Signet security-review findings are distinct, tightly scoped quick fixes, ~20 of them with file:line. They form the best ready-to-burn batch in the backlog.
- **grotto (55)**: ~10 one-line UX string/layout fixes (`u6v55.38–.45`). The rest is distribution ceremony (Snap Store, Launchpad SRU, installed GNOME acceptance "NOT RUN").
- **gnostr/gnome/zapstore (69)**: Zapstore/NIP-82 (`k4p14.*`) is a coherent, unstarted multi-component programme of 17 beads. `1v91` and `hoth` are epics with zero children that only point at design docs.
- **misc (83)**: LSan/TSan leak beads are narrow and distinct, not duplicates. The macOS `signer_endpoint` capability failure was filed 3–4 times (`klrq8`, `4hv51`, `299r0` → `u6v55.31`).
- **ci-release (22)**: pre-push no-op refusal filed twice (`xjy9p`/`3szdg`). `0cfsg.*` "nonblocking follow-up" beads keep qualification mismatches open indefinitely.

### Stale / Superseded (35; nostrc-0r8dc moved to unknown) — close after a glance
| id | conf | status | idle d | title | evidence |
|---|---|---|---|---|---|
| nostrc-ot2c.7 | high | open | 59 | [C6] Prove named real NIP-46 signer pre-login approval and … | Notes report real pre-login signer acceptance in 2026-09; check current remainder/status before closing. (nos… |
| nostrc-ca2xy | high | in_progress | -1 | Restore Windows installer CI on master | Notes report Windows configure/build/bundle/NSIS and artifact uploads passed; final regression commit db09919… |
| nostrc-rsbu | high | in_progress | 47 | W27 D independent review: repair dual-slot publication, ret… | Notes report all five findings fixed and final-tip gates passed; `git log`/notes cite `b627150c` |
| nostrc-3c7n | high | in_progress | 58 | [security] greeter artifact leaks NIP-46 pairing secret to … | Issue notes say fix landed on `rp-agent-922f5522-fix-greeter-artifact-secret-conf-f823b519`; test green |
| nostrc-z1fb | high | open | 59 | [B5-QR] NIP-46 QR (nostrconnect) login at the GDM greeter | QR greeter login is reported successful on a real phone; remaining layout polish is not this implementation s… |
| nostrc-rb0e.14 | high | open | 59 | [D-arch] Decide arm64 dev-loop vs amd64 release pin for acc… | Architecture decision was resolved by amd64 parity evidence on 2026-09-22. |
| nostrc-gaz | high | in_progress | 135 | nostrdb storage backend is an incomplete migration (NULL ke… | marmot-track-b merged to master 2026-07-08 (95726e6e6) |
| nostrc-bzd | high | in_progress | 135 | MLS enforcement bypass: create/process message silently fal… | marmot-track-b merged to master 2026-07-08 (95726e6e6) |
| nostrc-yvh | high | in_progress | 135 | Nostr event authentication missing: kind:443 KeyPackage eve… | marmot-track-b merged to master 2026-07-08 (95726e6e6) |
| nostrc-boq9.8 | high | open | 45 | Grotto: StoreKey/CreateProfile time out while the keyring p… | Commit ca9ae1b82 explicitly fixes keyring prompt timeout; icon issue is separately described |
| nostrc-taue | high | open | 52 | gnostr tests linked with --unresolved-symbols=ignore-in-obj… | nostrc-0cfsg.36.23 closed; test-loader failures repaired |
| nostrc-5w2i | high | open | 52 | M1: libnostr auto-reconnect (relay.c:1002-1015) never frees… | Replaced-connection cleanup described as fixed by closed bead `nostrc-xfjg` |
| nostrc-hexf | high | open | 52 | libmarmot Commit producers mutate the live group before gen… | notes cite 5b184066: staged-clone producer fix and regression test |
| nostrc-mugt | high | open | 53 | Windows Build (MSYS2) fails configure: a component requires… | Closed issue `nostrc-8o95q` resolved the Windows `gio-unix-2.0` configure failure. |
| nostrc-ixra | high | open | 54 | nostr-home-syncd: additive rescan slurps each file whole in… | `fd9aeb7bc` streams rescan hashing; remaining push-path limitation is separate from the stated additive resca… |
| nostrc-xmc | high | in_progress | 135 | Storage API lacks group/exporter-secret delete hooks needed… | marmot-track-b merged to master 2026-07-08 (95726e6e6) |
| nostrc-acn | high | in_progress | 135 | Message/welcome persistence metadata is fake or lossy (ids,… | marmot-track-b merged to master 2026-07-08 (95726e6e6) |
| nostrc-18uxi | high | open | 37 | Update AGENTS beads sync instructions for bd 1.0.3 | Root AGENTS now instruct supported tracker workflow; `bd sync` mandate is absent in current `AGENTS.md`. |
| nostrc-qgsn | high | open | 49 | gnostr-signer (CMake, Linux): no secret_store backend in th… | nostrc-prqu.2 closed; dormant libsecret keyring writers were routed/deleted |
| nostrc-yaa1 | high | open | 51 | Groundhog: two devices on one account (Marmot multi-device)… | Description states multi-device is non-normative/out of scope; revisit only if spec becomes normative |
| nostrc-c7tk | high | open | 51 | GhMlsService: expose the GroupData admin order (Owner) inst… | `gh_mls_group_dup_ordered_admins()` remains defined in `gh-mls-invitee.c:219`; closed keeper nostrc-z3dl clai… |
| nostrc-pdn5 | high | open | 52 | libmarmot: deprecate marmot_process_welcome (rumor-trusting… | Non-blocking libmarmot W20 review note; review final pass `4f63161c`. |
| nostrc-ugrz | high | open | 53 | nostrc CI ASAN runs with detect_leaks=0, hiding libmarmot l… | The cited staged-clone leak was fixed by commit `7f99ca5f`; current remaining leaks are not established here. |
| nostrc-qp24.8.1 | high | open | 52 | Guard Groundhog focus changes during active editing | Notes state absorbed by `nostrc-qp24.31`; focus guard and tests are already described as implemented. |
| nostrc-6quj | high | open | 60 | [ci] Add an SMB-disabled nostr-authd build to CI (SMB-off -… | SMB-off warning fix already present at lines 307–311 (gnome/nostr-homed/src/auth/nostr-authd.c); CI request i… |
| nostrc-tg1 | high | in_progress | 135 | Extension (0xF2EE) parsing accepts trailing bytes and lacks… | marmot-track-b merged to master 2026-07-08 (95726e6e6) |
| nostrc-u19cz.21 | high | open | -2 | libgo (Darwin): REALTIME condvar fallback keeps the per-par… | fipsd/docs/perf.md; Darwin condvar experiment removed after measured regression; baseline fallback retained |
| nostrc-hg1n | high | open | 54 | apps/gnostr test_plugin_publish_ack: refused-port case can … | Commits 52599f4e and 930bedc2 supersede the stale timeout/workaround comment |
| nostrc-41wr | high | open | 54 | gnostr-signer-daemon: Windows named-pipe NIP-5F handler byp… | Windows daemon build is disabled; reported handler is unreachable dead code |
| nostrc-a5fr | high | open | 54 | Epiphany: no WebExtension native messaging, so the NIP-07/W… | Issue says unsupported Epiphany behavior is documented in browser-extension/nip07/README.md |
| nostrc-14d | med | in_progress | 40 | Stabilize GNostr GTK timeline loading | cited commit b171bda1 is not reachable from any ref (never pushed); verify timeline on master then close or r… |
| nostrc-yao6d | med | open | 27 | Reconcile frozen workflow-count diagnostic accounting after… | nostrc-0cfsg.41 closed; notes label this historical accounting gap a nonblocking follow-up, not a delivery bl… |
| nostrc-qp24.16 | med | in_progress | 54 | W1b signer D-Bus: typed approval timeout and result binding | Typed timeout already implemented; remaining native/shared-consumer blockers are separately identified |
| nostrc-1cx | med | open | 13 | Signet SIG live relay verification ready | docs/reviews/signet-rc1-droplet-drill-2026-11-07.md; replaces obsolete relay.sharegap.net live-verification r… |
| nostrc-sei9 | med | open | 52 | Refresh local/groundhog-ci:24.04 image with sqlcipher and b… | Local image is explicitly described as stale; derived `local/groundhog-ci:24.04-g15` was used instead. |

### Duplicates (54) — close in favour of keeper
| id | keeper | keeper status | conf | title |
|---|---|---|---|---|
| nostrc-l7o7u | nostrc-y01id | closed | high | Signet images: remediate 29 unfixed bookworm HIGH/CRITICAL … |
| nostrc-lnp34 | nostrc-4nas9 | closed | high | Grotto advisory TSan bunker startup reports GLib temporary-… |
| nostrc-59b45 | nostrc-4nas9 | closed | high | Advisory Grotto TSan reports GLib temporary-file counter ra… |
| nostrc-5jif2 | nostrc-pcgu5 | closed | high | Investigate macOS conversation-view owner-remembered-consen… |
| nostrc-prqj4 | nostrc-r27qo | closed | high | Groundhog account-store checkpoint assertion flakes under p… |
| nostrc-2oxs | nostrc-hja5 | closed | high | Make relayd ignore unknown WebSocket subprotocol offers |
| nostrc-5ezz | nostrc-qp24.10.11 | closed | high | NIP-17 reaction wraps prompt for decryption again after res… |
| nostrc-t6g7 | nostrc-vlb4 | closed | high | groundhog-privacy-e2e PT-4 signer-call count races Alice's … |
| nostrc-ivo2 | nostrc-e9ou3 | closed | high | libgo: fiber paths build 1 ms BUSY/select deadlines from th… |
| nostrc-9a2b | nostrc-qp24.89 | closed | high | groundhog-e2e-dm two-accounts flakes under CPU load: assert… |
| nostrc-qp24.54 | nostrc-dk75 | closed | high | MLS tables under retention, expiry and group-forget purges … |
| nostrc-qp24.43 | nostrc-qp24.10.14 | closed | med | Reconcile recipient-10050 lookup relay sources with charter… |
| nostrc-k1ym | nostrc-ig0z | closed | high | Root CMake adds the mock-relay framework as 'testing/' but … |
| nostrc-fgfrt | nostrc-88o80 | closed | high | Groundhog GUI omnibus needs per-test private accessibility-… |
| nostrc-j0fc | nostrc-i3wq | closed | med | gnostr GTK real-bind heartbeat budget flakes under parallel… |
| nostrc-ne1e | nostrc-xry58.12 | closed | high | NIP-88 polls for NIP-17 DMs and NIP-29 groups |
| nostrc-qfer | nostrc-2lrz | closed | high | Report upstream to marmot-protocol/mdk: a kind:445 that fai… |
| nostrc-0kav | nostrc-nzof | closed | high | Groundhog encrypted groups: delivery details, admin promoti… |
| nostrc-qp24.90 | nostrc-pphoc | closed | high | Groundhog on libadwaita 1.5: a dialog closed within two fra… |
| nostrc-1db0 | nostrc-2um6 | closed | med | libmarmot: standalone Proposal messages are rejected (MARMO… |
| nostrc-nas8 | nostrc-qp24.92 | closed | high | groundhog-onboarding first-run-publishes flakes under paral… |
| nostrc-post | nostrc-ic36 | closed | high | Groundhog tests: aborted GTestDBus runs leak orphan dbus-da… |
| nostrc-bzm4m | nostrc-tyful | in_progress | high | Repair grotto, nip55l consumers and static CI at cfcb86296 |
| nostrc-0cfsg.8.1 | nostrc-0cfsg.36.13 | in_progress | med | Complete original MDK image/peer selector custody and full … |
| nostrc-hn8y | nostrc-2zcw9 | in_progress | high | Linux gate: GUI tests hit GLib-GObject-FATAL-CRITICAL objec… |
| nostrc-uq44f | nostrc-mk0ua | open | high | Selection inventory leaves HIG walkthrough evidence unclass… |
| nostrc-qdgge | nostrc-u6v55.32 | open | high | grotto-panels profile smoke test crashes on clean master |
| nostrc-299r0 | nostrc-u6v55.31 | open | high | Root legacy affected adapter cannot provision a metadata-br… |
| nostrc-4hv51 | nostrc-klrq8 | open | high | Affected macOS core gate refuses broad fixture closure with… |
| nostrc-x0p07 | nostrc-tmy84 | open | high | Headless nostr-gobject fixtures retain three baseline LSan … |
| nostrc-pbt0n | nostrc-t1vai | open | high | libhanami Linux baseline requires absent git2/sys/errors.h |
| nostrc-arqyo | nostrc-cx5sd | open | high | Shared nostr-gtk test consumers require gnostr-owned host s… |
| nostrc-7ckmr | nostrc-3hvsw | open | high | nostr-seal strict build fails when nostr-share publishing s… |
| nostrc-re6q | nostrc-1zsi | open | high | Convert the remaining GTestDBus tests to nostrc-test-bus (1… |
| nostrc-6c9t | nostrc-3hzu | open | high | libmarmot legacy Welcome: verify every member leaf's LeafNo… |
| nostrc-7h0e | nostrc-jwj0 | open | high | GNostrSubscription finalize abandons its owned NostrFilters… |
| nostrc-h5o3 | nostrc-9xf5 | in_progress | med | W20b UI: invitations from non-contacts are requests (review… |
| nostrc-rbfc | nostrc-2zcw9 | in_progress | high | groundhog-conversation-menu-gui blocked-page: GObject objec… |
| nostrc-qp24.23.1 | nostrc-qp24.57 | open | med | Outbox: D8 jitter for relays added after seal; retain-limit… |
| nostrc-7xnt | nostrc-dm6d | open | high | macOS clean CTest: relayd WebSocket contract tests receive … |
| nostrc-61e1w | nostrc-dn6i4 | open | high | fipsd bloom: FilterAnnounce counted sent at seal submit, lo… |
| nostrc-xlcfc | nostrc-i93e | open | high | groundhog-about-gui aborts on fatal GDK skipped-frame warni… |
| nostrc-xjy9p | nostrc-3szdg | open | high | pre-push rejects an already-up-to-date push with no refs |
| nostrc-x6arp | nostrc-4k8o0 | open | med | test_nostr_gtk_widget_churn_leaks flakes on macOS under loa… |
| nostrc-jyi3 | nostrc-an3m | open | high | test_nip04_error_uniformity is probabilistic: a tampered CB… |
| nostrc-csbr | nostrc-gzdn | open | med | gnostr event-item transaction timing budget flakes under pa… |
| nostrc-1sxx | nostrc-wruj | open | high | Linux gate Groundhog two-instance startup times out under p… |
| nostrc-lx6b | nostrc-gzdn | open | high | gnostr-test-event-item-txn-budget aborts once under a paral… |
| nostrc-k6oh | nostrc-0b99 | open | high | libmarmot adopted: 0x8006 receive-role leaf check is strict… |
| nostrc-9c06 | nostrc-vmcd | open | high | Groundhog: republish the exact pending KeyPackage on retry … |
| nostrc-wdlz | nostrc-qp24.4.11 | open | high | GhRelayScope paging: reuse one connection per relay for old… |
| nostrc-z226 | nostrc-xdg9 | in_progress | med | groundhog-relay-wire flakes under parallel ctest: port re-b… |
| nostrc-io0m | nostrc-cmmu | open | high | nostr-gtk tests do not build with BUILD_APPS=OFF (gnostr-wi… |
| nostrc-tumh | nostrc-hd8u | open | high | NIP-07 bridge: verify Flatpak Firefox (WebExtensions portal… |

### Empty epics (3)
| id | type | title | evidence |
|---|---|---|---|
| nostrc-qp24.15 | task | W8 release verification and versioning | nostrc-qp24.15.1 and .2 are both closed; no open child remains. |
| nostrc-1v91 | epic | [epic] GVfs Nostr backends — implement docs/designs/gvfs-nostr-backends.md (W0–… | Epic has zero children |
| nostrc-hoth | epic | [epic] Native EDS backends for Nostr — implement docs/designs/eds-nostr-backend… | Epic has zero children |

Near-empty epics (exactly one open child — close the epic when that child lands, or re-parent it):
- `nostrc-p15n5` (8 children, only `nostrc-p15n5.5` open) — Groundhog alpha 6 test drive
- `nostrc-72ox` (8 children, only `nostrc-mi3g` open) — gnostr AppImage: release.yml job never worked — make it build green in CI
- `nostrc-gfi8h` (8 children, only `nostrc-gfi8h.6` open) — Tier B2 — transports: shared layer, UDP, TCP, Tor/SOCKS5, Nym, Ethernet, BLE
- `nostrc-f12v2` (9 children, only `nostrc-f12v2.8` open) — Tier A4 — rekey machine, MMP metrics, probes, multipath paths, settlement
- `nostrc-mqrgk` (8 children, only `nostrc-mqrgk.6` open) — Groundhog: NIP-AC voice/video calls compatible with Amethyst and Nospeak
- `nostrc-h10m` (12 children, only `nostrc-h10m.8` open) — [E-portable-home] Portable $HOME from relays + Blossom (home-from-relay)
- `nostrc-iq1n9` (7 children, only `nostrc-iq1n9.7` open) — Tier B5 — tools and parity: fipsctl, fipstop, fips-gateway, profiler, packaging…

### Quick fixes (183; 69 high-confidence) — full list in CSV; high-confidence below
| id | P | title | evidence |
|---|---|---|---|
| nostrc-etlh8 | 1 | Account backend migration fixture outlives stack-backed list source | `test_migration` passes stack-local `&local` to async controller; `gnome/groundhog/tests/app/test_account_bac… |
| nostrc-fi7v8 | 1 | Groundhog .deb shares its package name with Ubuntu's groundhog game | packaging/debian-desktop/control is named as the collision site; Ubuntu package/version conflict is described. |
| nostrc-ir3r9 | 1 | Signet relay bridge does not release delivered event ownership | signet/src/relay_pool.c:135-168 callback frees JSON and ID but not incoming event |
| nostrc-qtpj9.6 | 2 | fipsd: align observable host defaults and metrics after wave26 pin bu… | fipsd/src/config/node.c and src/node/metrics.c; port observable defaults/counters and update goldens |
| nostrc-ke20w | 2 | Signer credential evidence scan treats CMake LastTestRun directory as… | `tests/selection/test_signer_credential_scope.py:184` is the reported `read_bytes()` site; traversal must ski… |
| nostrc-esa0j | 2 | Refresh pre-existing fips-packaging workflow inventory fingerprints | tests/selection/inventory.json fingerprints disagree with fips-packaging workflow per issue |
| nostrc-iv0r9 | 2 | Signet CI and Docker build omit libyaml required by root fipsd config… | signet/Dockerfile and Signet CI omit libyaml-dev; issue reports configure failure on unchanged build |
| nostrc-mt80b | 2 | Consumer context tests leak owned parents and filters under LSan | Specific ownership defects documented in `tests/test_subscription_backpressure_long.c:21` and `make_min_filte… |
| nostrc-azsb3 | 2 | Profile batching fixture leaks callback public-key copies under LSan | Concrete callback copy leak stack and test named in description: `test_profile_service_batching.c:51` |
| nostrc-q8d07 | 2 | NDB note-count write scratch allocation leaks under LSan | Concrete scratch allocation leak stack: `storage_ndb.c:1235` / `nostr_ndb_store.c:418` |
| nostrc-1own1 | 2 | GObject profile LRU fixture leaks copied metadata under LSan | Concrete metadata-copy leak stack: `nostr_profile_provider.c:256`; fixture ownership is the stated target. |
| nostrc-2hpem | 2 | Groundhog Linux CI helper still disables required nostr-gtk | scripts/groundhog-linux-ci.sh:41 is identified as the bad flag; narrow invocation correction. |
| nostrc-zacrr | 2 | Signet relay filter builder leaks moved filter shells | signet/src/relay_pool.c:1029-1056 filter is added without freeing moved filter shell |
| nostrc-u6v55.77 | 2 | Grotto release lacks grotto-panels packages its packages depend on | apps/grotto/packaging/debian/control:43 depends on panels; release workflow must attach panels packages |
| nostrc-hbj7a | 2 | Signet mgmt: gift-wrap replay dedup keyed by outer wrap id; re-wrappe… | signet/src/mgmt_protocol.c:1872; dedup targets outer wrap ID, not inner rumor identity |
| nostrc-x7xgw | 2 | nostr-homed portable-home sandbox does not compile on macOS | `gnome/nostr-homed/src/porthome/nh_porthome_sandbox.c:27` unconditionally includes Linux-only `sys/prctl.h`. |
| nostrc-tmy84 | 2 | Core audit fixtures and metrics snapshots leak under Linux LSan | `tests/test_subscription_backpressure_long.c:21` leaks caller-created parent; `metrics_collector.c:214` snaps… |
| nostrc-kts7j | 2 | NIP-01 fails to compile against the current core NostrFilterBuilder d… | Issue identifies conflicting declarations in `nips/nip01/include/nostr/nip01/nip01.h` and `libnostr/include/n… |
| nostrc-y6tyj | 2 | nostrdb empty filter clone invokes memcpy with NULL/0 | `third_party/nostrdb/src/nostrdb.c:643` NULL/0 memcpy path is explicitly reproducible |
| nostrc-ql5j0 | 2 | nostr-gtk Meson Blueprint targets write generated UI into tracked sou… | nostr-gtk/meson.build:61-76 writes generated UI into tracked source paths |
| nostrc-umfuh | 2 | Groundhog MLS group-files GUI hits invalid GdkSurface in parallel Lin… | nostrc-7qnod's fix is specifically a GdkSurface group-files crash; this invalid-surface issue may be related … |
| nostrc-3m5pd | 2 | GNOSTR clean Ninja build races Blueprint UI generation and resources.c | apps/gnostr/CMakeLists.txt:120-174 omits generated UI files from resource dependencies |
| nostrc-3hvsw | 2 | nostr-seal standalone build fails in disabled-publish stubs | Disabled feature stubs at `gnome/nostr-seal/src/nseal-publish.c:272-278` trigger unused-parameter errors. |
| nostrc-k4p14.1 | 2 | libnostr: add NIP-82 kind constants (32267, 30063, 3063) | libnostr/include/nostr-kinds.h is the concrete target for three constants |
| nostrc-8xfib.7 | 2 | Groundhog reference card: can_fetch ignores offline mode | gnome/groundhog/src/ui/gh-public-note-ui.c:429-434 checks writable store only; offline state is not checked. |
| nostrc-v1r8 | 2 | nostr_relay_auth leaks the AUTH event's content, id/pubkey/sig and, o… | `relay_auth_impl` constructs AUTH event and has `nostr_event_free(event)` cleanup at `relay.c:2216`; inspect … |
| nostrc-3914 | 2 | libnostr publish_and_wait timeout races relay_fail_pending_ok (waiter… | `relay_fail_pending_ok` swaps callback map then iterates old waiters unlocked (`relay.c:301-313`) |
| nostrc-zny5 | 2 | libnostr: nostr_normalize_url corrupts http(s) schemes (https://x -> … | `libnostr/src/utils.c:35-86` still lowercases URL and overwrites only scheme prefix |
| nostrc-nfwk | 2 | macOS clean CTest: webext host e2e assumes /proc/self/exe | Portable executable lookup and macOS E2E path are already implemented; remaining Linux regression test is the… |
| nostrc-8fyx9 | 3 | Signet parallel build-system FIDO tests race shared source-tree venv | signet/tests/run_fido_interop_external_check.sh; shared phase0/_build/venv has no synchronization |
| nostrc-50xx0 | 3 | Adopt the libnostr NIP-42 session in signet relay_pool and nostr-home… | signet/src/relay_pool.c:389 uses hand-built AUTH via nostr_relay_write; no session API adoption |
| nostrc-l06o5 | 3 | nip5f client: close() skips fd 0; connect() silently truncates long s… | `nips/nip5f/src/core/sock_client.c` needs fd>=0 close and overlong-path rejection |
| nostrc-xw26a | 3 | fipsd: test coverage for the hs_path_account deadline fold (roam arms… | fipsd/src/node/handlers/path.c; mutation check identified missing single-path roam wake-fold test |
| nostrc-1ll3e | 3 | scripts/grotto-tsan-runtime.sh does not work with clang (instrumented… | scripts/grotto-tsan-runtime.sh and exact clang failure are specified for correction |
| nostrc-u6v55.78 | 3 | Grotto macOS DMG still named GnostrSigner | apps/grotto/packaging/macos/create-dmg.sh:56 still sets DMG_NAME=GnostrSigner |
| nostrc-p4bcf | 3 | Release plan test has stale component count (24 expected, 25 declared) | tests/selection/test_release_plan.py stale 24-count assertion is a focused test-only correction. |
| nostrc-24y5k | 3 | Correct Signet Spaces retention assumptions: scoped write includes de… | signet/deploy/README.md; correct the documented Spaces DeleteObject/retention assumptions |
| nostrc-qe8yy | 3 | Signet backup: off-host upload recorded without read-back verification | signet/deploy/ops.py:255-285; upload success recorded without remote verification |
| nostrc-zx913 | 3 | Signet relay_pool: handle_event_json fails open on allocation failure… | signet/src/relay_pool.c:1309-1339 helper lacks allocation-failure rejection and zeroed view fields |
| nostrc-0nv36 | 3 | Signet audit logger: open lacks O_NOFOLLOW and does not tighten an ex… | signet/src/audit_logger.c:78-79 open omits O_NOFOLLOW and existing-file mode validation |
| nostrc-5efwz | 3 | signetctl list-agents --verify reports ok when stored pubkey is NULL | signet/src/signetctl_main.c:1321-1341 missing stored pubkey leaves verify status ok |
| nostrc-jw15k | 3 | Signet store: .plaintext-backup from legacy migration not forced 0600… | signet/src/store.c:139-143 creates plaintext migration backup without forced private mode/removal |
| nostrc-h8svi | 3 | Signet bootstrap /auth: lease issued for unknown agent_id; JSON respo… | signet/src/nostr_auth.c:209-219 accepts unknown-agent lease; bootstrap JSON interpolation remains |
| nostrc-65goc | 3 | Signet HTTP: MHD daemons run without connection timeout or limit | signet/src/health_server.c:372-379 and bootstrap_server.c:566-574 lack connection bounds |
| nostrc-pr0jv | 3 | Signet deploy: daemon-writable /opt/signet/config holds root-consumed… | signet/docker-compose.yml:31-35 mounts daemon-writable config containing root-consumed files |
| nostrc-505og | 3 | Signet passkeys: enabled-but-unavailable passkeys/CTAP warn and conti… | signet/src/signetd_main.c:823-852 warns and continues when configured passkey/CTAP service is unavailable |
| nostrc-00zw1 | 3 | Signet passkeys: fleet PSK file read without protected-file checks | signet/src/signet_config.c:207-210 reads PSK with g_file_get_contents; no protected-file validation |
| nostrc-6dx4o | 3 | Signet NIP-46: connect consumes secret and binds before deny-list ref… | signet/src/nip46_server.c:566-591 consumes/binds before deny-list check |
| nostrc-p9nyr | 3 | Signet: plaintext ws:// relays accepted in encrypted-production mode | libnostr/src/connection.c:1074-1080 accepts ws://; Signet production validation does not require wss |
| nostrc-2h11s | 3 | Signet NIP-46: replay cache evicts oldest at capacity and marks befor… | signet/src/nip46_server.c:491-495 and replay_cache.c:233-241 mark before auth and evict at capacity |
| nostrc-u6v55.41 | 3 | Preferences: rename group Privacy / Network to Privacy and Network | Target is apps/grotto/src/ui/page-settings.c:195 |
| nostrc-t4u81 | 3 | SimplePool boundary-only wakeups rely on the worker safety timeout | `libnostr/src/simplepool.c:1724` worker selection omits EOSE/CLOSED boundary wakeups. |
| nostrc-t1vai | 3 | libhanami accepts libgit2 1.7 but requires 1.9 backend headers | Same libgit2 1.7 accepted/1.9 header requirement; `nostrc-pbt0n` is the original blocker. |
| nostrc-3szdg | 3 | Reconcile no-op push refusal with landing-plane verification | scripts/pre-push:20-23 rejects empty ref input; xjy9p describes same no-op push refusal. |
| nostrc-9twl | 3 | test_connection_idle_writable uses fixed port 48731 and collides acro… | `tests/test_connection_idle_writable.c:48,123` binds fixed port 48731, confirmed current. |
| nostrc-i93e | 3 | groundhog-about-gui traps on skipped GDK frame under parallel macOS C… | Same issue remains in xlcfc; related issue is duplicate, not keeper evidence |
| nostrc-sqb2 | 3 | libmarmot test_large_commit_refused_quickly is flaky under load (wall… | test_adopted_commits.c:1822 uses wall-clock ratio; replace with non-flaky work/absolute bound |
| nostrc-puw1 | 3 | Groundhog NIP-17 attachments: size before read and refuse GVfs FUSE p… | gh_attachment_ui_offer_file at src/app/gh-attachment-ui.c:522; mls-media has the stated guard pattern |
| nostrc-b55p | 3 | Adopted groups: message retention 0x8005 is validated and kept but no… | Notes narrow remaining issue to 0x8005 retention only; known component is refused when required. |
| nostrc-l8re | 3 | libnostr: nostr_relay_query_events() loses a CLOSED reason; COUNT pro… | `relay.c:2289` query-events path remains; issue also identifies COUNT send-failure cleanup |
| nostrc-an3m | 3 | test_nip04_error_uniformity flakes ~1/256: a tampered last CBC byte c… | Same probabilistic NIP-04 CBC tamper test and valid-padding failure mode |
| nostrc-f1av | 3 | libnostr: nostr_event_sign leaves the private key and keypair on the … | `libnostr/src/event.c:706-805` keeps decoded private key/keypair stack copies without wiping |
| nostrc-jmfq | 3 | libnostr nostr.pc omits libnostrgo and static link dependencies | `libnostr/libnostr.pc.in` omits libnostrgo and static dependency closure |
| nostrc-s6tf | 3 | nips/nip44 installs headers only: no nostr_nip44_core library or pkg-… | `nips/nip44/CMakeLists.txt` does not install core library or pkg-config metadata |
| nostrc-1xbk | 3 | test_syncd_broker_seed_drop writes porthome-status.json into the real… | `tests/integration/nh_syncd_spawn.h` already provides HOME/XDG sandboxing; use it in the named test. |
| nostrc-5loj | 3 | nostr-home-fuse: clean SIGTERM stop exits 6 (unit ends failed) | `gnome/nostr-homed/src/porthome-fuse/nostr-home-fuse.c:999` uses `fuse_main`; clean signal handling is a boun… |
| nostrc-ijtf | 3 | pam-configs profile: pam-auth-update parser warns on comment lines wi… | Profile exists; comment block around lines 38–42 is identified as parser warning source (gnome/nostr-homed/pa… |
| nostrc-0c69 | 4 | nostr-settings: Files page keep_metadata subtitle is stale after nost… | `gnome/nostr-settings/src/ui/nss-page-files.c:227` current stale text; `nostr-share/README.md` documents clea… |
| nostrc-iheg | 4 | browser-extension/nip07 README still says remembered decisions live i… | README statement is outdated; signer-grants.ini replaces signer-acl.ini |

### Stale `in_progress` claims (52 idle >30 days)
`nostrc-3bt`(205d), `nostrc-4cp`(205d), `nostrc-gaz`(135d), `nostrc-bzd`(135d), `nostrc-yvh`(135d), `nostrc-xmc`(135d), `nostrc-acn`(135d), `nostrc-tg1`(135d), `nostrc-svsj`(105d), `nostrc-8rxk`(103d), `nostrc-ot2c.1`(61d), `nostrc-zcll.1`(61d), `nostrc-nxpb.1`(61d), `nostrc-rb0e.10`(60d), `nostrc-zcll.2`(60d), `nostrc-nxpb.4`(60d), `nostrc-rb0e.7`(60d), `nostrc-rb0e.6`(60d), `nostrc-ot2c.5`(59d), `nostrc-ot2c.4`(59d), `nostrc-ot2c.3`(59d), `nostrc-zcll.7`(59d), `nostrc-m4jh`(59d), `nostrc-ecrx`(59d), `nostrc-3c7n`(58d), `nostrc-0xd3`(55d), `nostrc-nzvi`(55d), `nostrc-rb0e.12`(55d), `nostrc-qp24.8.2`(54d), `nostrc-qp24.16`(54d), `nostrc-nfwk`(54d), `nostrc-7xnt`(54d), `nostrc-qp24.9`(54d), `nostrc-qp24.8`(54d), `nostrc-qp24.5`(54d), `nostrc-qp24.4`(54d), `nostrc-qp24.3`(54d), `nostrc-qp24.2`(54d), `nostrc-prqu.17`(54d), `nostrc-tumh`(54d), `nostrc-prjb`(54d), `nostrc-doif`(52d), `nostrc-qp24.12.2`(52d), `nostrc-xdg9`(52d), `nostrc-kzun`(51d), `nostrc-9xf5`(51d), `nostrc-qp24.13`(51d), `nostrc-w1m0`(50d), `nostrc-hn8y`(47d), `nostrc-rsbu`(47d), `nostrc-4j37h`(41d), `nostrc-14d`(40d)


## Investigation Log

### Phase 1 – Structural pre-pass
**Hypothesis:** a large share of the backlog is mechanically closable (empty epics, stale claims, duplicates).
**Findings:** only 3 truly empty epics; 52 stale claims; 7 active–active and 12 active–closed title-near-duplicates. Title similarity alone finds few duplicates.
**Conclusion:** partly confirmed. Mechanical cleanup is worth about 15% of the backlog, not most of it.

### Phase 1.5 – Intake attribution (since 2026-09-01, 1,943 beads)
| Channel (regex heuristic) | Created | Still active | Close rate |
|---|---|---|---|
| standalone | 759 | 295 | 61% |
| plan decomposition (epic/child) | 668 | 173 | 74% |
| CI/test failure | 242 | 62 | 74% |
| follow-up filed during other work | 178 | 74 | 58% |
| audit/review finding | 96 | 28 | 71% |

739/1,943 descriptions reference another bead. Top creation days: 09-29 (185), 09-27 (125), 09-26 (106), 09-28 (97); 181 of the 26–29 Sep burst roll up to `nostrc-prqu` (GNOME primitive). Historically only 81 closures cite duplicate/stale/obsolete/superseded, so earlier waves closed little by triage.
**Conclusion:** intake is dominated by plan decomposition and follow-ups spawned from other work. Follow-ups have the lowest close rate.

### Phase 2 – context_builder / Oracle (root-cause question)
The Oracle found that `AGENTS.md` "Scope and delivery" and `.windsurf/rules/beads.md` ("Track ALL work in bd") make every session a bead producer. Dated plan/investigation docs (`docs/plans/gnome-integration-and-samba-server-2026-09-25.md`, `docs/investigations/gnome-gtk-nostr-planned-not-implemented-2026-09-26.md`) decompose work into dozens of children. `scripts/add-gnome-integration-beads.sh` batch-creates with no title de-dup. The `.beads/hooks/*` wrappers only call `bd hooks run` and do **not** auto-create beads (hypothesis eliminated). `nostrc-1r5d.5` is the canonical unclosable gate.

### Phase 3 – Slice verification (10 explore agents)
See Investigator Findings. All 647 rows were returned (no gaps).

## Root Cause
Ranked by contribution the evidence supports:

1. **Intake outran closure from September.** 1,943 beads were created from 2026-09-01 to 11-21 (694/709/540 per month, versus 109–119 in July and August). Closures rose too (375 → 529) but stayed ~170–320/month behind. The largest identified channels are plan decomposition into epics/children (668; e.g. `docs/plans/gnome-integration-and-samba-server-2026-09-25.md`; 181 beads under `nostrc-prqu` in the 26–29 Sep burst) and follow-ups filed mid-task (178). The mechanism is explicit in policy: `AGENTS.md` "Scope and delivery" ("File unrelated bugs and optional hardening as separate beads") plus "Issue tracking and collaboration", and `.windsurf/rules/beads.md` ("Track ALL work in bd"). There is no admission check (search existing/closed beads, require a reproducer), so the same flake or finding gets filed again. 54 duplicates are verified, 22 of them re-filings of issues that are already closed. Timing evidence covers activity only: the 513-bead burst coincided with 601 commits. The exact policy history for September is not established.
2. **Much of what remains is genuine work, and its acceptance boundaries are hard to reach.** 273 high-effort beads, 78 of them ceremony. These gates bundle shipped implementation with owner-only, lab or installed-system evidence. The canonical case is `nostrc-1r5d.5`: zero required skips across Samba/GDM/AD/CMake/Meson, and "do not narrow scope". Such gates can be completed or formally retired, but no agent session can close them, so they accumulate.
3. **Reconciliation debt inflates the count.** 52 `in_progress` claims idle >30 days. Six Marmot beads still "await merge" of `marmot-track-b`, which landed 2026-07-08 (`95726e6e6`). `nostrc-14d`'s only implementation commit (`b171bda1`) was never pushed and is now unreachable. Parents stay open after all their children close. Nothing in the repo checks for these conditions; the `.beads/hooks/*` wrappers only call `bd hooks run`, so automation neither creates nor reaps beads.

**Eliminated:** hook-driven auto-creation (the hook wrappers contain no `bd create`). Empty epics as a major factor (only 3). Title-level duplication as the main duplicate source (only 19 near-identical title pairs; real duplicates are re-filings with different wording).

## Recommendations
Ordered so intake changes land before cleanup. Otherwise the count refills, as it did after earlier waves.

1. **Admission rule** — `AGENTS.md` "Issue tracking and collaboration" (and mirror it in `.windsurf/rules/beads.md`). Before `bd create`, search active *and* closed beads (`bd search`, `bd list --all --title-contains`). New bugs need a current reproducer or source evidence. A recurring failure gets a comment on the keeper (reopen if needed) rather than a new bead. Optional hardening is filed once at P3/P4 with no children until it is prioritized. *Addresses: duplicates, follow-up and audit intake, premature decomposition.*
2. **Split implementation from acceptance** — `AGENTS.md` "Scope and delivery". An implementation bead closes when code lands with a reachable SHA. Each acceptance tail is its own bead with a named owner, environment and finite checklist. Use `bd dep` blocking edges only for real blockers. *Addresses: ceremony and high-effort friction; parents that never close.*
3. **Durable handoff** — `AGENTS.md` "Landing and cleanup". `bd close --reason` must carry a reachable commit, a duplicate keeper or a supersession decision. A bead may not stay `in_progress` on an unpushed commit; push to a named branch or release the claim. *Addresses: lost work like `nostrc-14d`; stale claims.*
4. **Align `.windsurf/rules/beads.md` with `AGENTS.md`.** Remove the unconditional `bd sync`/auto-sync assertions (the rationale behind stale `nostrc-18uxi`) so there is one lifecycle.
5. **Report-only reconciliation helper** — e.g. `scripts/beads-reconcile.py`, reading `bd list --all --json` and git. It prints stale claims, duplicates whose keeper is closed, parents with all children closed, beads awaiting merges already in master, and unreachable cited SHAs. It never closes anything itself (actions go through `bd` by a human or agent) and writes no ledger. The scripts under `/tmp/beads-triage/` (`prepass.py`, `merge.py`, the commit-reachability check) are a working prototype. *Prevents the next cleanup wave from being needed.*
6. **If `scripts/add-gnome-integration-beads.sh` (or similar generators) stays in use,** turn its "no title de-dup" warning into a preflight title check.

### Execution order for the buckets (each step uses `final-buckets.csv`)
1. Land recommendations 1–3 first.
2. **Low risk:** the 22 duplicates with a closed keeper, then the six `marmot-track-b` beads, then the remaining 20 high-confidence stale beads (one `bd close --reason` each, citing the evidence column).
3. Remaining 32 duplicates: confirm scope, then close with the keeper id. Note that 9 are medium-confidence.
4. Stale claims (52): confirm the owner and whether the work is reachable, then release the claim or record the next action. Releasing a claim is not closing the issue. Recover `nostrc-14d` first.
5. Empty epics: `nostrc-qp24.15` (children closed) can be closed. `1v91` and `hoth` are unstarted design-doc epics: either decompose them when prioritized or close them as not-now.
6. Burn down the 69 high-confidence quick fixes (the Signet security findings and Grotto `u6v55.38–.45` UX strings are the densest batches). Validate the other 114 before committing capacity.
7. **Owner disposition for the 78 ceremony beads:** for each, complete the evidence, defer with an explicit owner/environment prerequisite, or retire it with a recorded decision. Keep mandatory release/security gates such as `nostrc-1r5d.*` until a decision is recorded.
8. Unknowns (99): check current reproducibility before fixing or closing. Review-nit bundles (`qc4s`, `k3pb`, `lkn7`, `ctks`) need the original review reopened, or closing as unverifiable.

## Preventive Measures
- Watch net flow, not the total: track created vs closed per week (the monthly table above is one `bd list --all --json` query away). A cleanup wave that doesn't change intake will refill.
- Run the reconciliation report at session start (report-only) so reconciliation debt surfaces within a week, not after 135 days.
- Treat "closed bead ≠ working deliverable" and "open bead ≠ undone work" as symmetric. Every close carries evidence, and every open bead older than ~30 days with landed commits gets checked.
- Re-run this triage cheaply: the Jev pass costs about $0.03 per 650 beads and ~12 s. Agent verification is the expensive part, and the structural checks catch most reconciliation debt without it.

## Follow-up: stale bucket verification (2026-11-21)
Three read-only agents re-checked all 35 stale-bucket beads against code and git on master (`beads-triage-2026-11-21/STALE-VERIFY-BRIEF.md`), and the coordinator spot-checked every proposed close.

**Closed (13)**, each with a reason that cites a commit on master, a file:line, or a keeper: `bzd`, `yvh`, `xmc`, `acn`, `tg1` (merged in `95726e6e6`); `14d` (landed as `3a8b2e871`; its cited `b171bda1` was never pushed); `mugt` (superseded by `8o95q`); `ixra`, `a5fr`, `rb0e.14`, `18uxi`, `sei9`; `c7tk` (duplicate of closed `z3dl`).

**Not closed:**
- `z1fb`: implementation and real-phone acceptance are on master, but `bd` refuses the close because of a blocking dependency on open `nostrc-zcll.6`. Owner decision: drop the edge or wait.
- `yaa1`: owner decision. Multi-device is out of scope until the spec makes it normative; close it as won't-do if you agree.
- `ot2c.7`: keep. The acceptance in `9e9a87539` used a headless signer stand-in, and the bead's design says a placeholder is not a real-client substitute.
- `ca2xy`: keep. It was claimed today by an active session (`land/ci-windows`).
- Kept because part of the scope is still undone (18): `gaz` (NOSTRDB=ON path never compiled), `hexf` (`5b184066` not on master), `pdn5` (`marmot_process_welcome` still exported, not deprecated), `qp24.8.1`, `qp24.16`, `rsbu` and `3c7n` (fixes only on unmerged branches), `yao6d`, `1cx`, `6quj` (SMB-off CI build missing), `ugrz` (`detect_leaks=0` still in `nostrc-ci.yml`), `boq9.8`, `taue` (unresolved-symbol link flags at `apps/gnostr/CMakeLists.txt:1132,1329`), `5w2i`, `qgsn`, `u19cz.21`, `hg1n`, `41wr`.

The triage over-called this bucket. Only 13 of 35 were provably done, mostly because bead notes claimed fixes that sat on unmerged branches or were never pushed.

## Follow-up: duplicate bucket verification (2026-11-21)
Three read-only agents compared both beads in each of the 53 pairs (`bzm4m` was left out because it was claimed today), using `beads-triage-2026-11-21/DUP-VERIFY-BRIEF.md` and `dup-pairs-dump.md`. The coordinator re-checked every pair with weak or contradictory evidence, and confirmed that each closed keeper's fix is on master (b79be9b66, 8cc7c27e, 9eb6cfc8e, 555cfccb7, 22f629475, 2656b2a4c, b00d931d9).

**Closed as duplicates (39).** 37 went through `bd duplicate --of`, so the relation is recorded. `l7o7u` and `qdgge` already had another link type, so they were closed with a reason naming the keeper.
- Closed keeper, fix on master (17): `l7o7u`, `lnp34`, `59b45`, `5jif2`, `prqj4`, `t6g7`, `ivo2`, `9a2b`, `qp24.43`, `k1ym`, `j0fc`, `ne1e`, `0kav`, `qp24.90`, `1db0`, `nas8`, `post`.
- Open keeper (22): `h5o3`, `rbfc`, `z226`, `uq44f`, `qdgge`, `4hv51`, `pbt0n`, `arqyo`, `7ckmr`, `re6q`, `6c9t`, `7h0e`, `qp24.23.1`, `xlcfc`, `xjy9p`, `jyi3`, `csbr`, `lx6b`, `k6oh`, `9c06`, `wdlz`, `io0m`. Where the duplicate carried extra detail, a comment was added to the keeper (14 comments).

**Kept (14):**
- Distinct work: `2oxs` (arbitrary subprotocols vs. the keeper's `wss` mismatch), `5ezz` (reaction wraps vs. rejected wraps), `qp24.54` (exporter secrets/snapshots/group state, broader than the plaintext scrub in `dk75`), `299r0`, `x0p07` (different leak sites), `hn8y`, `7xnt`, `61e1w`, `x6arp`, `1sxx`, `tumh`.
- `fgfrt`: recurrence. It was filed after `88o80` closed, and that fix covered image dependencies, not per-test bus isolation.
- `qfer`: the upstream MDK report is still owed, and the closed keeper only mitigated locally.
- `0cfsg.8.1`: in progress, and overlaps `0cfsg.36.13` only at medium confidence. Owner should merge the two lanes.

**Side finding:** `dk75` was closed as "fixed on marmot/w25-convergence 48cd35ef (not pushed)". That commit is not on master, so it is worth re-checking under the new handoff rule.

## Follow-up: quick-fix implementation (2026-11-21)
All 183 quick-fix beads were split across five agents in separate worktrees (`core`, `libmarmot`, `groundhog`, `signet-fips`, `apps`). Work that landed in the wrong lane was handed to the lane that owns it. Every lane was reviewed and merged into an integration branch. A combined broad gate ran there (`scripts/test-gate.sh`, 445 checks planned across 22 lanes), and it fixed six regressions between lanes in five commits. Every remaining failure was reproduced on base `f55f97f00`, or is a stated environment limit. A protocol-smell review found nothing blocking (`docs/reviews/quick-wins-protocol-review-2026-11-21.md`). Its finding 2 was fixed (`b8edbb199`), and findings 1 and 3 were filed as `nostrc-j9o4h` and `nostrc-qwwwr`. One version pass was applied (`55c77e7f5`): Signet 0.10.0, libnostr 2.5.0, and patch bumps for libmarmot, marmot-gobject, nostr-gobject, Groundhog, Grotto, nostr-gtk, nostr-settings and grotto-panels. Local `master` was fast-forwarded to `b8edbb199`. It is **not pushed**.

| Outcome | Beads | Tracker action |
|---|---|---|
| FIXED | 84 | closed, citing the fix commit on master |
| ALREADY_FIXED | 39 | closed, citing the commit or file |
| NOT_QUICK | 40 | left open, comment with reason |
| NEEDS_DECISION | 11 | left open, comment with reason |
| NEEDS_ENV | 8 | left open, comment with reason |
| BLOCKED | 1 (`qtpj9.6`, open dependency) | left open, comment with reason |

The triage over-estimated this bucket too. Only 46% of "quick fixes" were quick and still needed. 21% were already done, and 33% needed real design, an owner decision or hardware.

## Follow-up: reconciliation pass (2026-11-22)
`scripts/beads-reconcile.py` flagged 119 beads. 103 were checked; the others were 13 beads already reviewed and kept on 2026-11-21 and 3 with an active claim. Three read-only agents checked them against master (`RECON-VERIFY-BRIEF.md`, `recon-targets-dump.md`), and the coordinator spot-checked every close.

- **Closed (1):** `gaz`. The fix 93482d2ac4 is on master, the nostrdb path is in the default build (`WITH_NOSTRDB=ON`), and the contract test passes. This corrects the stale pass's KEEP.
- **Stale claims released to open (45):** each now has a comment recording what landed and what remains, so `in_progress` again means active work.
- **Kept (52):** still-valid work. Most cite landed commits as context or partial fixes, and an acceptance, Linux or interop step remains. The coordinator overrode the agent's CLOSE on `u19cz` because it still has 5 open children.
- **Owner decisions (6):**
  - `2zcw9`: upstream GTK icon-cache race. Report it upstream, mitigate, or accept it.
  - `9n2n9`: only the Launchpad/SRU filing remains.
  - `hoth`: needs answers to `docs/designs/eds-nostr-backends.md` §17.
  - `k2d0c` and `nmefa`: rc.1 accepted the deferred risk. Close or defer?
  - `svsj`: confirm that nostrconnect posting now works.

Takeaway: `landed_work` is a poor signal for closing beads. Only 1 of 71 was really done, because beads cite commits as history, not as the delivery. The useful result was resetting stale claims.
