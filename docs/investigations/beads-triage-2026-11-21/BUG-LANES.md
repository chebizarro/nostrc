# Open-bug lanes (2026-11-22)

Each lane implements its listed bugs. Prior notes (triage evidence, quick-win classification) are hints; read the bead and verify against current master.


## Lane `core` (22 bugs)

- `nostrc-3c7n` P1 [security] greeter artifact leaks NIP-46 pairing secret to local users (P1) — _prior:_ Issue notes say fix landed on `rp-agent-922f5522-fix-greeter-artifact-secret-conf-f823b519`; test green
- `nostrc-kvjq` P1 libnostr: per-connection writer lease count (removes relay-wide lease-wait deadlock class) — _prior:_ NOT_QUICK: relay.c:813 retirement still waits on relay-wide leases; writer/handshake/adoption ownership and deterministic race tests need a dedicated change
- `nostrc-vthyc` P1 grotto-panels/no-secrets rejects GTK selection-model imports added by the identity-picker fix
- `nostrc-2oxs` P2 Make relayd ignore unknown WebSocket subprotocol offers — _prior:_ Same arbitrary WebSocket subprotocol offer/upgrade behavior and relayd outcome
- `nostrc-3914` P2 libnostr publish_and_wait timeout races relay_fail_pending_ok (waiter use-after-free) — _prior:_ NOT_QUICK: Publish and AUTH share waiter ownership; needs a complete map/publisher lifetime repair with disconnect/timeout tests
- `nostrc-5djt` P2 relayd_session_relay_storage fails on linux/amd64: event lost across restart — _prior:_ Failure is specific to linux/amd64 emulation; real x86_64 reproduction is missing
- `nostrc-5w2i` P2 M1: libnostr auto-reconnect (relay.c:1002-1015) never frees the old connection's channels or queued frames (leak per reconnect) — _prior:_ Replaced-connection cleanup described as fixed by closed bead `nostrc-xfjg`
- `nostrc-8zr0d` P2 macOS gobject relay test targets fail to resolve secp256k1 library — _prior:_ No source/build evidence here to determine if secp256k1 link-line issue persists
- `nostrc-cx5sd` P2 Shared nostr-gtk baseline leaves application-only symbols unresolved in standalone consumers — _prior:_ nostrc-qp24.2 partial implementation; 130 private symbol refs and installed-consumer issues remain
- `nostrc-fuun` P2 [identity] seeder/authority must skip uids already present in /etc/passwd; acceptance scripts must userdel throwaway users — _prior:_ NOT_QUICK: Shared files-only collision checks remain; SMB cleanup already calls userdel
- `nostrc-gf4j` P2 libnostr reconnect re-fires subscriptions whose caller-owned filters may be freed — _prior:_ Subscription cancellation/filter ownership contract crosses reconnect, async free, and header API
- `nostrc-gyxf4` P2 libnostr: do not timer-retry permanent CLOSED subscription rejections — _prior:_ Generic pool CLOSED retry policy requires state-aware reconciliation and protocol regression tests
- `nostrc-jjqw` P2 Pool/one-shot consumers of core sub channels can lose stored EVENTs racing EOSE — _prior:_ NOT_QUICK: Core SimplePool is ordered; GObject query/paginate/stream consumers still need coordinated EOSE drains and per-consumer burst regressions
- `nostrc-4zyo` P3 libgo: child contexts do not reference their parent (use-after-free if a background parent is freed first) — _prior:_ NOT_QUICK: context.c:249 retains a bare parent while go_context_free bypasses refcounts; needs a coordinated public lifetime repair
- `nostrc-b4g8` P3 libnostr: nostr_relay_connect() landing as the message loop exits leaves a connection with no reader — _prior:_ NOT_QUICK: relay.c:1509 clears message_loop_active without rechecking the installed connection; needs a hook-driven reader/writer ownership regression
- `nostrc-btzb` P3 session relay: superseded replaceable/addressable versions likely stay stored and served (nostrdb has no delete) — _prior:_ Issue says old addressable versions may remain served; end-to-end query assertion not yet run
- `nostrc-cmmu` P3 [build] full-tree test targets miss link/include guards (apps/gnostr + nostr-gtk) when BUILD_APPS/BUILD_TESTING on — _prior:_ nostrc-io0m covers same nostr-gtk BUILD_APPS=OFF missing test dependencies
- `nostrc-dcqz` P3 lws_context_destroy closes fd 0 with plugin-enabled libwebsockets: testing/ mock relay, relayd, grelay, test fixtures — _prior:_ NEEDS_ENV: Reported plugin-enabled libwebsockets 4.5.8 environment unavailable; current host uses 5.1.0
- `nostrc-dm6d` P3 relayd on macOS: Unix-socket clients upgrade but frames never reach nostr_cb (Homebrew libwebsockets 4.5.8) — _prior:_ Same macOS relayd WebSocket contract failure on Homebrew libwebsockets 4.5.8
- `nostrc-do2o5` P3 Root test targets should honor disabled NIP subset options
- `nostrc-fdg3` P3 gnostr-signer-daemon: TCP IPC lane never decrements active_connections (lockout after max_connections) — _prior:_ NOT_QUICK: Requires close notification plus safe IPC-server lifetime handling
- `nostrc-v624` P3 libgo: blocking channel waiters can miss wakeups with GO_CHANNEL_REFINED_SIGNALING=OFF (stale was_empty/was_full snapshots) — _prior:_ NOT_QUICK: Several MPMC paths and the disabled refined-signaling configuration need deterministic wakeup regressions

## Lane `libmarmot` (15 bugs)

- `nostrc-rsbu` P1 W27 D independent review: repair dual-slot publication, retirement, and media UI lifetime — _prior:_ Notes report all five findings fixed and final-tip gates passed; `git log`/notes cite `b627150c`
- `nostrc-ruwy` P1 gnostr mls-groups must not render non-chat inner kinds (agent-stream 1200-1202 etc.) before adopted KeyPackages are published — _prior:_ Related two-instance bus/startup failures, but candidate ji2j concerns unrelated MLS agent-text display.
- `nostrc-3hzu` P2 libmarmot Welcome join does not validate the ratchet tree's LeafNodes (RFC 9420 §12.4.3.1) — _prior:_ NOT_QUICK: Full imported-tree validation needs more than extending the adopted-only signature loop
- `nostrc-d1oq` P2 libmarmot nostrdb storage backend never runs in the contract test, and crashes when it does — _prior:_ Backend is skipped with directory input and crashes with file input; test and production backend both need repair.
- `nostrc-hexf` P2 libmarmot Commit producers mutate the live group before generate_update_path can fail — _prior:_ notes cite 5b184066: staged-clone producer fix and regression test
- `nostrc-oq0x0` P2 desktop.signer.linux: nostr_seal_signer denied request in Ubuntu 24.04 amd64 emulation — _prior:_ Single emulated signer denial; no native or unchanged-master reproduction is recorded.
- `nostrc-su0v` P2 libmarmot: a withdrawn message's processed marker stays; if its branch wins again it is never re-delivered — _prior:_ NOT_QUICK: Reorg redelivery needs transactional processed-marker handling; storage API has no marker-delete operation
- `nostrc-u6v55.32` P2 Shared panels smoke-host profile frame barrier fails on Ubuntu 24.04 arm64 Xvfb — _prior:_ bd show: reciprocal relation and same profile smoke-host failure on clean master
- `nostrc-wafb` P2 libmarmot Add proposals are not checked for group compatibility (RFC 9420 §7.3 steps 3-4) — _prior:_ Related to nostrc-zbmb, but add/group capability checks differ; same-work evidence unavailable
- `nostrc-yo95` P2 libmarmot: a received Commit that removes us fails with MLS_PROCESS_MESSAGE instead of evicting the group — _prior:_ Removal authentication without new path secret plus distinct evicted state and zeroization needs protocol/API work.
- `nostrc-d13t` P3 libmarmot inner-event dedupe is global, not per group: the same message sent to two groups within a second is delivered in only one — _prior:_ Global dedupe issue remains distinct from Groundhog's group-keyed seen set; affects libmarmot and conversation store.
- `nostrc-jmfq` P3 libnostr nostr.pc omits libnostrgo and static link dependencies — _prior:_ NOT_QUICK: nostr.pc omits libnostrgo and private dependencies; conditional/private nostrdb packaging makes this more than a linker-flag edit
- `nostrc-rh29` P3 libmarmot: a re-encrypted copy of a PrivateMessage Commit competes with the original — _prior:_ Needs confirm supported Commit wire forms and whether digest can use authenticated-content bytes
- `nostrc-s6tf` P3 nips/nip44 installs headers only: no nostr_nip44_core library or pkg-config file — _prior:_ NOT_QUICK: NIP-44 archive installation exists at CMakeLists.txt:40; pkg-config metadata and coordinated installed libmarmot closure remain
- `nostrc-x215` P3 libmarmot: MIP-01 v1 group image_key is the encryption key itself, but MarmotGroup drops the version — _prior:_ Related to g5zw but different layer: MarmotGroup drops legacy image-key version; verify current group data API

## Lane `groundhog` (38 bugs)

- `nostrc-6w6z` P1 NIP-17 reaction outbox rejects multibyte emoji rumor as invalid UTF-8 — _prior:_ Candidate 9ik4 concerns invalid/oversized store-admission retries, not emoji serialization; no same-work evidence.
- `nostrc-er14x` P1 Groundhog: move encrypted store access off the main thread — _prior:_ Description spans async/store ownership, ingest, history paging, ordering, and signature verification.
- `nostrc-hn8y` P1 Linux gate: GUI tests hit GLib-GObject-FATAL-CRITICAL object_ref '!object_already_finalized' under load (mls-ui-gui/new-group-formats, conversation-menu-gui/blocked-page) — _prior:_ Same GTK object_ref failure under GUI load; 2zcw9 has the hosted stack attribution to GTK icon cache.
- `nostrc-lyyxc` P1 Grotto release deb uses /usr/local trusted approver and misses libnostr-json search path — _prior:_ Needs release-artifact verification; description cites alpha1 package behavior, no current artifact evidence
- `nostrc-pf4gd` P1 Linux gate: Groundhog MLS key-package count fails serial retry — _prior:_ No source change named; requires reproducing count mismatch and distinguishing publication from test isolation.
- `nostrc-q1974` P1 Linux gate: Groundhog NIP-29 history resume fails in unchanged baseline — _prior:_ No source change named; Linux history-resume failure lacks an established cause.
- `nostrc-2be6z` P2 macOS Groundhog still carries two libnostr copies (dylib embedding) — _prior:_ Issue states ELF fix does not apply to Apple dylib embedding; remaining macOS linkage problem.
- `nostrc-44vhc` P2 Groundhog hosted sanitizer jobs don't run the call suites — _prior:_ Explicit deliberate workflow change adding nine call suites; not a selection-only repair.
- `nostrc-5clfn` P2 Segfault at exit in leftover NIP-11 fetch thread (nostr_nip11_fetch_info via curl/OpenSSL) — _prior:_ Single observed exit-time crash; need repro/current shutdown ownership evidence to judge validity and effort.
- `nostrc-5ezz` P2 NIP-17 reaction wraps prompt for decryption again after restart — _prior:_ Same repeated signer prompt for previously rejected DM inbox wraps; closed bead records durable rejected-wrap handling.
- `nostrc-73su` P2 groundhog-ci.yml builds no test-groundhog-expiry, -auth-policy or -contact-directory, so CI's 'Not Run' check fails — _prior:_ Need inspect .github/workflows/groundhog-ci.yml build targets
- `nostrc-7xnt` P2 macOS clean CTest: relayd WebSocket contract tests receive no replies — _prior:_ Same macOS relayd WebSocket tests receive no replies on Homebrew libwebsockets 4.5.8
- `nostrc-boq9.3` P2 Groundhog: message-list spacing is at the wrong level — _prior:_ Candidate .6 concerns outer padding; this bead describes spacing between message groups
- `nostrc-c9wt` P2 Groundhog: relay URLs chosen by other people (10050, nprofile hints, NIP-29) are dialled without a public-address check in direct mode — _prior:_ Applies address filtering to multiple untrusted relay URL sources with direct-mode/test exceptions.
- `nostrc-hiav` P2 Do not remove local reaction until deletion is durably queued — _prior:_ NOT_QUICK: Requires durable completion handling across three deletion backends.
- `nostrc-lz0w` P2 NIP-17 fixture rejects non-ASCII subject with event-id mismatch — _prior:_ Historical fixture failure was superseded by a successful ASCII snapshot run; no confirmation production UTF-8 behavior is affected.
- `nostrc-ow0c` P2 libmarmot: MarmotStorage.rollback_snapshot rewinds MLS sender ratchets (key reuse if used within an epoch) — _prior:_ Public storage snapshot rollback contract may need API or ratchet lifecycle redesign; issue notes hazard.
- `nostrc-qp24.53` P2 groundhog-dm-send: under heavy load /groundhog/dm-send/interrupts aborts and orphans its GTestDBus dbus-daemon (ctest waits 90 s) — _prior:_ Need inspect test bus harness and macOS crash-lifecycle ownership
- `nostrc-s9nk` P2 build: -DWITH_NOSTRDB=OFF -DLIBNOSTR_WITH_NOSTRDB=OFF cannot build nostr_gobject or nip57 — _prior:_ Issue describes disabled-nostrdb build failures; current option guards/fallback not inspected
- `nostrc-v0nf` P2 Groundhog download policy: user's own public IPv6/WAN IPv4 addresses (router admin pages) pass gh_net_address_is_public — _prior:_ Requires host interface-prefix and discovered WAN address policy, beyond current public-address check.
- `nostrc-v22od` P2 Groundhog OG/picture image limits drifted from privacy charter (2 MiB PNG/JPEG vs 6 MiB any GTK format) — _prior:_ Conflict between charter and implementation; user-visible policy must be decided before code-vs-charter classification.
- `nostrc-x055` P2 Groundhog NIP-29: page backfill with until when a relay caps its answer; flag rooms 'may be incomplete' — _prior:_ nostrc-cpwf/e4514f10 covers relay-cap backfill; incomplete-history UI and on-demand paging remain
- `nostrc-0vvc` P3 Groundhog download policy: local-use NAT64 64:ff9b:1::/48 forms with non-standard embedding classified public; special-purpose ranges treated as public — _prior:_ IPv6 special-purpose classification and IANA range policy need broader networking review.
- `nostrc-13q5` P3 GhMlsService: network flap reported as an account change; caller cancellables ignored (review L6) — _prior:_ NOT_QUICK: Requires operation cancellation propagation and network/generation separation.
- `nostrc-8gbp` P3 Groundhog: devices added by a deferred Commit applied when our pending Commit is cleared lose 'added by' — _prior:_ Needs verify whether libmarmot exposes deferred-commit committer attribution after clear
- `nostrc-9ik4` P3 Groundhog store mode: rumor refused by GhStore bounds is retried (signer prompt) every session — _prior:_ Requires reproducer confirming invalid UTF-8 can pass libnostr parsing; otherwise premise is unresolved.
- `nostrc-etx6n` P3 Groundhog MLS-service omnibus exceeds 300s on isolated Linux VM under -j2 — _prior:_ One omnibus timeout and isolated pass; cause remains unclassified
- `nostrc-f7s7` P3 Groundhog MLS backfill: a relay that starts late with unique older events is applied after the others' flush — _prior:_ Holding silent subscribed relays delays flush; requires latency/ordering policy decision
- `nostrc-fgfrt` P3 Groundhog GUI omnibus needs per-test private accessibility-bus isolation — _prior:_ Same private accessibility-bus isolation issue; 88o80 is the prior hosted GUI sanitizer issue
- `nostrc-ipvlh` P3 Groundhog About nprofile DM flow opens the wrong dialog type (also on master) — _prior:_ NEEDS_ENV: Reported Ubuntu VM dialog failure not reproduced; Linux LSan fails separately.
- `nostrc-j9o4h` P3 Groundhog relay: backoff never resets for relays that never send EOSE
- `nostrc-jpwe` P3 Groundhog onboarding: in Tor mode with Tor unreachable, relay checks fail with no Tor explanation — _prior:_ NOT_QUICK: Needs onboarding Tor-state wiring and Network Settings action.
- `nostrc-jwj0` P3 nostr-gobject GNostrSubscription leaks its background context, core subscription and filters — _prior:_ Multiple leak sites; nostrc-7h0e duplicates only its filters subset
- `nostrc-l3n7` P3 Groundhog MLS: more than 32 messages per second from one sender can stay unreadable — _prior:_ NOT_QUICK: Requires generation-aware backfill/ratchet-retention design, not timeout changes or test spacing.
- `nostrc-ljtd` P3 GhMlsService: a Commit round that cannot start is neither completed nor retried (review L3) — _prior:_ NOT_QUICK: Needs staged-commit waiter/retry handling with deterministic failure coverage.
- `nostrc-odyg` P3 nips/nip29: group-id charset and equal-timestamp replacement lag the NIP-29/NIP-01 spec — _prior:_ Spec changes affect shared NIP-29 merge helpers and public `nostr_group_t` layout.
- `nostrc-qc4s` P3 Groundhog: the app code that reads the last-seen marker for backfill notifications is untested (surviving mutant) — _prior:_ Review note only (“W18 non-blocking #3”); missing finding details and target.
- `nostrc-5595` P4 GNostrSubscription: keep a relay's CLOSED reason when the backlog ceiling trips while draining ahead of it — _prior:_ NOT_QUICK: An overflow marker can reach the main queue before the relay reason; needs an ordering-safe repair, not a late string replacement

## Lane `signet-fips` (6 bugs)

- `nostrc-3ski6` P2 fipsd: authenticated TCP flood can lose post-rekey application progress after simultaneous FSP opens — _prior:_ Issue reports one TSan failure and multiple passes; needs live session/counter capture to distinguish crossing from dataplane loss
- `nostrc-fnnyh` P2 Signet management ingress wire reconnect duplicates subscription id on macOS — _prior:_ Needs focused macOS reconnect reproduction; failure reported only in one CMake profile
- `nostrc-4np3z` P3 Signet relay pool accumulates duplicate REQs per relay (startup CONNECTED re-subscribe, reconnect re-fire + re-subscribe) — _prior:_ NOT_QUICK: Needs per-relay subscription retirement/generation work while preserving admission boundaries.
- `nostrc-61e1w` P3 fipsd bloom: FilterAnnounce counted sent at seal submit, lost if dropped stale/refused at completion — _prior:_ .beads/issues.jsonl:1670; explicit discovered-from dependency; hypothesis concerns same bloom convergence failure
- `nostrc-qwwwr` P3 Signet NIP-46: undecryptable/unparseable requests bypass replay and timestamp checks
- `nostrc-wvxnd` P3 Package boundary guard rejects existing FIPS settle fuzz fake includes

## Lane `apps` (31 bugs)

- `nostrc-0cfsg.36.16` P1 core ASan: repair three legacy exclusions after 45-app ownership enrollment — _prior:_ Nonblocking follow-up remains explicitly unresolved; no delivery acceptance: bead description/notes
- `nostrc-0cfsg.36.24` P1 Grotto ASan: reconcile 58 physical failure cases into causal repair cells — _prior:_ Explicitly unresolved nonblocking sanitizer follow-up; 58 recorded failures
- `nostrc-1gqwr` P1 Bunker E2E: previously unpaired raw-wrong envelope signs after peer later pairs — _prior:_ No current source or commit comparison for the bunker E2E failure; issue identifies branch-specific evidence only.
- `nostrc-p15n5.5` P1 Media viewer: adopt Gnostr's black panel with overlaid controls — _prior:_ Empty description; cannot verify target UI or whether the requested visual change remains valid.
- `nostrc-boq9.8` P2 Grotto: StoreKey/CreateProfile time out while the keyring prompt is open; setup assistant shows the gnostr footprint logo — _prior:_ Commit ca9ae1b82 explicitly fixes keyring prompt timeout; icon issue is separately described
- `nostrc-cc6ja` P2 Repeated Backup deep-link navigation pushes a duplicate backup page tag — _prior:_ Failure was observed on historical commit `5086a5270`; no current-master check is cited.
- `nostrc-e4v6` P2 sharegap.net nginx client_max_body_size below DESIGN chunk (1 MiB vs 4 MiB) — _prior:_ Closed `nostrc-t44z` is a measurement/probe, not the requested server config change; current server/config state unverified.
- `nostrc-hd8u` P2 Flatpak Firefox: WebExtensions-portal native messaging stops after GetPipes (Invalid process ID: 0) — _prior:_ Needs current Firefox/portal pipe evidence or upstream comparison to establish cause/valid path
- `nostrc-hmrgk` P2 Grotto native UI-layout diagnostic: retention, QR geometry and Spanish precondition failures — _prior:_ Several diagnostic assertions; no master baseline or established attribution
- `nostrc-klrq8` P2 Legacy broad macOS gate refuses unprovisioned signer fixture after registration expansion — _prior:_ Same unprovisioned signer_endpoint broad macOS failure; candidate records same adapter refusal.
- `nostrc-mk0ua` P2 Affected gate selector guard rejects tracked HIG screenshot evidence on ca1a0b746 — _prior:_ nostrc-uq44f: same HIG walkthrough evidence remains unclassified in selection inventory.
- `nostrc-ojtu3` P2 Upstream GTK 4.14 file chooser loses path-bar info/list and cancelled enumeration errors — _prior:_ Upstream GTK 4.14 has multiple separate cleanup paths; waiting for fixed stock GTK.
- `nostrc-p21ry` P2 Native WebLN helper tests fail closed: browser bridge caller unidentified on macOS — _prior:_ Native caller identity contract is unresolved; issue itself says reproduce on master before fixing.
- `nostrc-rjp1z` P2 Grotto panels native Quartz editor reopen can crash in GTK layout — _prior:_ Native Quartz crash reproduced; lifetime/layout cause not established
- `nostrc-taue` P2 gnostr tests linked with --unresolved-symbols=ignore-in-object-files fail to load on Linux — _prior:_ nostrc-0cfsg.36.23 closed; test-loader failures repaired
- `nostrc-u6v55.28` P2 grotto / grotto-panels debs reuse the same version across builds, so a changed panels ABI is not picked up by apt (undefined reference to grotto_profile_info_free on the VM) — _prior:_ Package build identity and strict runtime dependency span Debian/RPM and CI
- `nostrc-u6v55.31` P2 Settings host affected adapter refuses fixture closure as unprovisioned signer_endpoint — _prior:_ Adapter refuses fixture closure; cause/model fix needs investigation
- `nostrc-yao6d` P2 Reconcile frozen workflow-count diagnostic accounting after selective CI cutover — _prior:_ nostrc-0cfsg.41 closed; notes label this historical accounting gap a nonblocking follow-up, not a delivery blocker.
- `nostrc-ymq9s` P2 Grotto profile integration native load: default-badge barrier fails9of10 — _prior:_ Failure is documented, but no master baseline or established cause
- `nostrc-5loj` P3 nostr-home-fuse: clean SIGTERM stop exits 6 (unit ends failed) — _prior:_ NEEDS_ENV: Mounted Linux FUSE signal/stop verification unavailable
- `nostrc-cg9ke` P3 grotto-panels management fixture collides with installed desktop executable names
- `nostrc-ctks` P3 GhAuthPolicy lows: self-copy status stays 'Sending…' when its AUTH prompt is queued behind another; AUTH event created_at set at attempt start can exceed the 600 s window after a long queue — _prior:_ Only review reference and two terse low findings; exact affected code/required behavior is missing.
- `nostrc-dgnxe` P3 pkcs11: gnostr-pkcs11 p11-kit module is a non-functional stub with a broken install descriptor — _prior:_ PKCS#11 has null function table, bad install path, missing dependency and no tests
- `nostrc-dn6i4` P3 TCP two-node fixture can miss bloom convergence under severe CPU throttling — _prior:_ `nostrc-61e1w` is a production hypothesis, not the same as this severe-CPU fixture convergence failure; related only.
- `nostrc-i4tq` P3 Pre-push gate low items: silent exit when ctest dies before summary; runs caller's linux-gate.sh not the candidate's; no pruning of images/volumes; docker info without timeout — _prior:_ Description lists four separate low-severity hook/runtime findings; source evidence and acceptance are not supplied.
- `nostrc-n82go` P3 Selector publication tests reject multi-entry Grotto Debian changelog
- `nostrc-qahkw` P3 Visibility NIP generator fixture incompatible with canonical options template
- `nostrc-qgsn` P3 gnostr-signer (CMake, Linux): no secret_store backend in the GUI, so has_secret is always FALSE and backup sheets cannot read the nsec — _prior:_ nostrc-prqu.2 closed; dormant libsecret keyring writers were routed/deleted
- `nostrc-ttlob` P3 Grotto inactive-permission dialog clips GtkBox on Ubuntu 24.04 Xvfb
- `nostrc-u6v55.68` P3 Investigate modal GtkMessageDialog retained between ui-layout cases — _prior:_ Fixture evidence identifies modal focus symptom, but producer/teardown cause remains unknown
- `nostrc-xbdqf` P3 Grotto Preferences minimum width at libadwaita 1.5 narrow window — _prior:_ Observed width warning is version-specific; needs reproduction/strategy without private-widget workaround
