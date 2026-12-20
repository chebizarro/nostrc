# P3/P4 and nonblocking follow-ups: review list (2026-11-22)

152 active beads. The suggestion is a mechanical first cut. **KEEP**: it blocks an open P0–P2 bead or was filed in the last 14 days. **CLOSE**: P4, or a review nit/follow-up idle more than 30 days. **DEFER**: everything else (icebox; reversible).

Mark your verdict in the first column (`ok`, `keep`, `close` or `defer`), or tell me group-level rules, e.g. "close every review nit" or "keep all security".

| Suggestion | Count |
|---|---|
| KEEP | 27 |
| DEFER | 101 |
| CLOSE | 24 |

## KEEP (27)

| Verdict | Bead | P | Type | Age d | Idle d | Title | Why |
|---|---|---|---|---|---|---|---|
| | `iq1n9` | 3 | epic | 7 | 7 | Tier B5 — tools and parity: fipsctl, fipstop, fips-gateway, profiler, packaging, Windows/F | filed 7d ago |
| | `gfi8h.6` | 3 | task | 7 | 7 | BLE transport: BlueZ, CoreBluetooth and the radio-bridge/agent model (per-platform sub-tas | filed 7d ago |
| | `etx6n` | 3 | bug | 1 | 1 | Groundhog MLS-service omnibus exceeds 300s on isolated Linux VM under -j2 | filed 1d ago |
| | `fgfrt` | 3 | bug | 1 | 1 | Groundhog GUI omnibus needs per-test private accessibility-bus isolation | filed 1d ago |
| | `ipvlh` | 3 | bug | 1 | 1 | Groundhog About nprofile DM flow opens the wrong dialog type (also on master) | filed 1d ago |
| | `50xx0` | 3 | task | 1 | 1 | Adopt the libnostr NIP-42 session in signet relay_pool and nostr-homed syncd (hand-rolled  | filed 1d ago |
| | `090as` | 3 | task | 1 | 1 | Groundhog: move GhRelayScope/GhRelayPublish NIP-42 state machine onto the libnostr session | filed 1d ago |
| | `1uyih` | 3 | task | 1 | 1 | fipsd: per-packet monotonic clock reads in dataplane and libgo timed select | filed 1d ago |
| | `ov6k4` | 3 | task | 1 | 1 | fipsd: outbound fused seal job (FSP+FMP+send in one job) deferred | filed 1d ago |
| | `akn6b` | 3 | task | 1 | 1 | fipsd Windows: worker-side UDP send is disabled (send_concurrent false) | filed 1d ago |
| | `f66sr.12` | 3 | task | 0 | 0 | Interop: upstream native-echo example has a stale macOS platform gate | filed 0d ago |
| | `61e1w` | 3 | bug | 0 | 0 | fipsd bloom: FilterAnnounce counted sent at seal submit, lost if dropped stale/refused at  | filed 0d ago |
| | `dn6i4` | 3 | bug | 0 | 0 | TCP two-node fixture can miss bloom convergence under severe CPU throttling | filed 0d ago |
| | `ttlob` | 3 | bug | -1 | -1 | Grotto inactive-permission dialog clips GtkBox on Ubuntu 24.04 Xvfb | filed -1d ago |
| | `do2o5` | 3 | bug | -1 | -1 | Root test targets should honor disabled NIP subset options | filed -1d ago |
| | `qahkw` | 3 | bug | -1 | -1 | Visibility NIP generator fixture incompatible with canonical options template | filed -1d ago |
| | `wvxnd` | 3 | bug | -1 | -1 | Package boundary guard rejects existing FIPS settle fuzz fake includes | filed -1d ago |
| | `n82go` | 3 | bug | -1 | -1 | Selector publication tests reject multi-entry Grotto Debian changelog | filed -1d ago |
| | `cg9ke` | 3 | bug | -1 | -1 | grotto-panels management fixture collides with installed desktop executable names | filed -1d ago |
| | `s3yhe` | 3 | task | -1 | -1 | GNostr: migrate app-local NIP-78 codec to shared nip78 | filed -1d ago |
| | `qwwwr` | 3 | bug | -1 | -1 | Signet NIP-46: undecryptable/unparseable requests bypass replay and timestamp checks | filed -1d ago |
| | `j9o4h` | 3 | bug | -1 | -1 | Groundhog relay: backoff never resets for relays that never send EOSE | filed -1d ago |
| | `u19cz.20` | 3 | task | 1 | -1 | fipsd: inline data-lane sends at moderate rates are one datagram per sendmmsg (no GSO burs | filed 1d ago |
| | `u19cz.12` | 3 | task | 1 | -1 | fipsd: hand UDP receive batches to the dispatcher in one channel hop and pool transport ev | filed 1d ago |
| | `u19cz.10` | 3 | task | 1 | -1 | libgo/fipsd: all fibers of a busy daemon share one scheduler worker (second worker idle) | filed 1d ago |
| | `iq1n9.7` | 4 | task | 7 | 7 | FreeBSD and pfSense packaging | filed 7d ago |
| | `u19cz.21` | 4 | task | 1 | -1 | libgo (Darwin): REALTIME condvar fallback keeps the per-park sleeper signal (u19cz.14 skip | filed 1d ago |

## DEFER (101)

| Verdict | Bead | P | Type | Age d | Idle d | Title | Why |
|---|---|---|---|---|---|---|---|
| | `0cfsg.8.1` | 1 | task | 29 | 28 | Complete original MDK image/peer selector custody and full input ownership | P1, idle 28d |
| | `6quj` | 3 | task | 61 | 61 | [ci] Add an SMB-disabled nostr-authd build to CI (SMB-off -Werror regression) | P3, idle 61d |
| | `cmmu` | 3 | bug | 60 | 60 | [build] full-tree test targets miss link/include guards (apps/gnostr + nostr-gtk) when BUI | P3, idle 60d |
| | `1v91` | 3 | epic | 56 | 56 | [epic] GVfs Nostr backends — implement docs/designs/gvfs-nostr-backends.md (W0–W10) | P3, idle 56d |
| | `hoth` | 3 | epic | 56 | 56 | [epic] Native EDS backends for Nostr — implement docs/designs/eds-nostr-backends.md (W0–W1 | P3, idle 56d |
| | `bys1` | 3 | task | 56 | 56 | nostr-homed-seed: valid n_ names return 'operation_mismatch' after u7su+9yrr fixes | P3, idle 56d |
| | `b6h1` | 3 | feature | 56 | 56 | Samba server v2: VFS plugin for share materialization | P3, idle 56d |
| | `dcqz` | 3 | bug | 55 | 55 | lws_context_destroy closes fd 0 with plugin-enabled libwebsockets: testing/ mock relay, re | P3, idle 55d |
| | `6oaq` | 3 | task | 55 | 55 | nostr-home-syncd: snapshot state lives as a full jansson tree (hundreds of MB for a 200k-e | P3, idle 55d |
| | `e4wf` | 3 | feature | 55 | 55 | nostr-share: offer a BUD-02 delete of a blob a failed public attempt uploaded before switc | P3, idle 55d |
| | `pw0d` | 3 | feature | 55 | 55 | session relay: per-connection 'cache write, do not federate' marker on relay.sock | P3, idle 55d |
| | `kyvy` | 3 | feature | 55 | 55 | gnostr nip29-groups: migrate participation to a moved group and keep the user's kind:10009 | P3, idle 55d |
| | `fdg3` | 3 | bug | 55 | 55 | gnostr-signer-daemon: TCP IPC lane never decrements active_connections (lockout after max_ | P3, idle 55d |
| | `dm6d` | 3 | bug | 55 | 55 | relayd on macOS: Unix-socket clients upgrade but frames never reach nostr_cb (Homebrew lib | P3, idle 55d |
| | `uaba` | 3 | task | 55 | 55 | nostr-dispatcher: check org.gnostr.gnostr and org.gnostr.Client share a pid before Handler | P3, idle 55d |
| | `btzb` | 3 | bug | 55 | 55 | session relay: superseded replaceable/addressable versions likely stay stored and served ( | P3, idle 55d |
| | `5loj` | 3 | bug | 55 | 55 | nostr-home-fuse: clean SIGTERM stop exits 6 (unit ends failed) | P3, idle 55d |
| | `d6tg` | 3 | task | 54 | 54 | libmarmot: linkable, parameterized storage contract suite | P3, idle 54d |
| | `qp24.10.18` | 3 | task | 54 | 54 | DM inbox: a permanently failed or AUTH-declined inbox relay holds the checkpoint forever | P3, idle 54d |
| | `qp24.51` | 3 | task | 54 | 54 | GhStore: message search index migration (FTS5 missing in Ubuntu SQLCipher 4.5.6) | P3, idle 54d |
| | `qp24.50` | 3 | task | 54 | 54 | GhStore: prepared-statement cache for the admission/backfill hot path | P3, idle 54d |
| | `qp24.49` | 3 | task | 54 | 54 | GhStore: quick_check on every open scales with store size | P3, idle 54d |
| | `idll` | 3 | task | 54 | 54 | libmarmot cannot emit by-reference Commits; mls_commit_serialize ignores is_ref | P3, idle 54d |
| | `jmfq` | 3 | bug | 54 | 54 | libnostr nostr.pc omits libnostrgo and static link dependencies | P3, idle 54d |
| | `s6tf` | 3 | bug | 54 | 54 | nips/nip44 installs headers only: no nostr_nip44_core library or pkg-config file | P3, idle 54d |
| | `odyg` | 3 | bug | 54 | 54 | nips/nip29: group-id charset and equal-timestamp replacement lag the NIP-29/NIP-01 spec | P3, idle 54d |
| | `pdn5` | 3 | task | 53 | 53 | libmarmot: deprecate marmot_process_welcome (rumor-trusting) in favour of marmot_process_w | P3, idle 53d |
| | `4cg9` | 3 | task | 53 | 53 | NIP-29 refused-group metadata read: add a time bound, persist the waiting flag, fix the st | P3, idle 53d |
| | `v7cp` | 3 | task | 53 | 53 | libmarmot: release exporter secrets of epochs outside any retention window | P3, idle 53d |
| | `d13t` | 3 | bug | 53 | 53 | libmarmot inner-event dedupe is global, not per group: the same message sent to two groups | P3, idle 53d |
| | `dxb9` | 3 | task | 53 | 53 | libmarmot: MarmotConfig out_of_order_tolerance and max_forward_distance are not applied to | P3, idle 53d |
| | `f83m` | 3 | task | 53 | 53 | Groundhog attachments: byte-level upload and download progress | P3, idle 53d |
| | `0vvc` | 3 | bug | 53 | 53 | Groundhog download policy: local-use NAT64 64:ff9b:1::/48 forms with non-standard embeddin | P3, idle 53d |
| | `532h` | 3 | task | 53 | 53 | Groundhog: kind-15 interop test against an independent client's upload | P3, idle 53d |
| | `3y2j` | 3 | task | 53 | 53 | Groundhog check_privacy: attachment downloads only from a user action | P3, idle 53d |
| | `4v2n` | 3 | bug | 53 | 53 | libnostr: COUNT serializer conflates NIP-45 request and response | P3, idle 53d |
| | `jpwe` | 3 | bug | 53 | 53 | Groundhog onboarding: in Tor mode with Tor unreachable, relay checks fail with no Tor expl | P3, idle 53d |
| | `v624` | 3 | bug | 53 | 53 | libgo: blocking channel waiters can miss wakeups with GO_CHANNEL_REFINED_SIGNALING=OFF (st | P3, idle 53d |
| | `avj7` | 3 | task | 53 | 53 | Groundhog NIP-29: open nostr: group links (naddr / host'id?invite=) in Join Group | P3, idle 53d |
| | `i1sk` | 3 | task | 53 | 53 | Groundhog NIP-29: per-relay role policy source so admin rights show as allowed | P3, idle 53d |
| | `2lpm` | 3 | task | 53 | 53 | Groundhog NIP-29: drafts for relay-group conversations | P3, idle 53d |
| | `ficd` | 3 | task | 53 | 53 | Groundhog NIP-29: 'Remove Message' (9005) in the message context menu for group admins | P3, idle 53d |
| | `7a5x` | 3 | task | 53 | 53 | Groundhog: stable Tor isolation labels per purpose (acct/inbox, acct/self-discovery) | P3, idle 53d |
| | `hk4s` | 3 | task | 53 | 53 | Groundhog: show 'insecure relay skipped' in relay lists (PT-5 UI half) | P3, idle 53d |
| | `253z` | 3 | feature | 53 | 53 | Groundhog: honour desktop proxy settings for relays in System mode | P3, idle 53d |
| | `nh0r` | 3 | task | 53 | 53 | libmarmot: enforce remaining RFC 9420 §12.2 Commit validity rules | P3, idle 53d |
| | `ue8f` | 3 | task | 53 | 53 | nostr-gobject: keep the relay's CLOSED reason when a consumer closes with CLOSED still que | P3, idle 53d |
| | `qp24.79` | 3 | task | 53 | 53 | Per-sender block list and Unblock UI (contacts.blocked) | P3, idle 53d |
| | `jwj0` | 3 | bug | 53 | 53 | nostr-gobject GNostrSubscription leaks its background context, core subscription and filte | P3, idle 53d |
| | `qp24.73` | 3 | task | 53 | 53 | Groundhog: per-contact block for multi-party NIP-17 rooms (contacts.blocked) | P3, idle 53d |
| | `xn4b` | 3 | task | 53 | 53 | Groundhog: replying in a room with unloaded unread history marks that history read | P3, idle 53d |
| | `qp24.69` | 3 | task | 53 | 53 | Contact directory: contact's 10002 write relays as lookup sources | P3, idle 53d |
| | `m5hs` | 3 | task | 53 | 53 | Groundhog notifications: freedesktop backend body markup at preview level | P3, idle 53d |
| | `qp24.57` | 3 | task | 53 | 53 | Outbox: prune stored signed wraps 7 days after settle (charter §3.3) | P3, idle 53d |
| | `9ik4` | 3 | bug | 53 | 53 | Groundhog store mode: rumor refused by GhStore bounds is retried (signer prompt) every ses | P3, idle 53d |
| | `nbtu` | 3 | task | 53 | 53 | GhSigner closes a private D-Bus connection per signer call: transient GLib EBADF warning o | P3, idle 53d |
| | `qp24.8.1` | 3 | task | 55 | 53 | Guard Groundhog focus changes during active editing | P3, idle 53d |
| | `b4g8` | 3 | bug | 52 | 52 | libnostr: nostr_relay_connect() landing as the message loop exits leaves a connection with | P3, idle 52d |
| | `4zyo` | 3 | bug | 52 | 52 | libgo: child contexts do not reference their parent (use-after-free if a background parent | P3, idle 52d |
| | `ho1z` | 3 | bug | 52 | 52 | Groundhog: an invitation is listed although accepting it is certain to fail (Welcome tree  | P3, idle 52d |
| | `yaa1` | 3 | task | 52 | 52 | Groundhog: two devices on one account (Marmot multi-device) is out of scope; record it | P3, idle 52d |
| | `lvdp` | 3 | task | 52 | 52 | libmarmot: a removed member cannot verify its removal fully (admin can end a group for one | P3, idle 52d |
| | `f7s7` | 3 | bug | 52 | 52 | Groundhog MLS backfill: a relay that starts late with unique older events is applied after | P3, idle 52d |
| | `l3n7` | 3 | bug | 52 | 52 | Groundhog MLS: more than 32 messages per second from one sender can stay unreadable | P3, idle 52d |
| | `tjrn` | 3 | task | 52 | 52 | End-to-end backpressure for lossless GNostrSubscription (libnostr drops on a full subscrip | P3, idle 52d |
| | `69r0` | 3 | task | 51 | 51 | Groundhog: retry legacy-KeyPackage NIP-09 deletion on relays that refused it | P3, idle 51d |
| | `as6q` | 3 | task | 51 | 51 | Groundhog: libmarmot message rows (ids, epoch, times; no plaintext) outlive forget and lea | P3, idle 51d |
| | `3wme` | 3 | task | 51 | 51 | Groundhog: say a conflict was resolved in groups not on screen | P3, idle 51d |
| | `qeyg` | 3 | task | 51 | 51 | MDK 0.11 driver: judge received imeta with marmot-app's own parse_media_attachment + valid | P3, idle 51d |
| | `7e0k` | 3 | task | 51 | 51 | libmarmot: convergence record cost per message (decode of five retained states) | P3, idle 51d |
| | `8ave` | 3 | task | 51 | 51 | MDK 0.11 harness: group picture both ways (0x8002 on a local Blossom) | P3, idle 51d |
| | `8gbp` | 3 | bug | 51 | 51 | Groundhog: devices added by a deferred Commit applied when our pending Commit is cleared l | P3, idle 51d |
| | `2vxb` | 3 | task | 51 | 51 | libmarmot adopted: surface a refused winning competitor (retained parent) as MARMOT_ERR_CO | P3, idle 51d |
| | `tba2` | 3 | task | 51 | 51 | libmarmot adopted: standalone Add/Remove/Update proposals and GroupContextExtensions are r | P3, idle 51d |
| | `izss` | 3 | bug | 51 | 51 | libmarmot: duplicate Welcome (already a member) opened with a single-use KeyPackage leaves | P3, idle 51d |
| | `rh29` | 3 | bug | 51 | 51 | libmarmot: a re-encrypted copy of a PrivateMessage Commit competes with the original | P3, idle 51d |
| | `b55p` | 3 | task | 51 | 51 | Adopted groups: message retention 0x8005 is validated and kept but not honoured (required  | P3, idle 51d |
| | `b25u` | 3 | feature | 51 | 51 | groundhog: durable timeline row for '<name> left the group' | P3, idle 51d |
| | `1z8n` | 3 | feature | 51 | 51 | groundhog: let an admin step down and then leave for everyone | P3, idle 51d |
| | `o208` | 3 | task | 51 | 51 | libmarmot: optional read-only encrypted-media-v1 references | P3, idle 51d |
| | `qfer` | 3 | task | 51 | 51 | Report upstream to marmot-protocol/mdk: a kind:445 that fails once is never retried (Faile | P3, idle 51d |
| | `x215` | 3 | bug | 51 | 51 | libmarmot: MIP-01 v1 group image_key is the encryption key itself, but MarmotGroup drops t | P3, idle 51d |
| | `qgsn` | 3 | bug | 50 | 50 | gnostr-signer (CMake, Linux): no secret_store backend in the GUI, so has_secret is always  | P3, idle 50d |
| | `7rdm` | 3 | task | 48 | 48 | Session relay federation tee backend still uses synchronous nostrdb put_event | P3, idle 48d |
| | `n198x` | 3 | feature | 45 | 45 | libnostr: Tor/SOCKS5 (remote DNS) support for relay connections | P3, idle 45d |
| | `k4p14.10` | 3 | task | 42 | 42 | Dispatcher/Groundhog hooks for NIP-82 installs | P3, idle 42d |
| | `k4p14.14` | 3 | feature | 41 | 41 | Capuchin: optional sign-in, zaps to publishers, follow-graph hints | P3, idle 41d |
| | `k4p14.9` | 3 | feature | 42 | 41 | Publish nostrc apps via maintainer keys; project key for ported apps | P3, idle 41d |
| | `dgnxe` | 3 | bug | 26 | 26 | pkcs11: gnostr-pkcs11 p11-kit module is a non-functional stub with a broken install descri | P3, idle 26d |
| | `xbdqf` | 3 | bug | 17 | 17 | Grotto Preferences minimum width at libadwaita 1.5 narrow window | P3, idle 17d |
| | `4np3z` | 3 | bug | 14 | 14 | Signet relay pool accumulates duplicate REQs per relay (startup CONNECTED re-subscribe, re | P3, idle 14d |
| | `mu8zv` | 3 | task | 14 | 14 | Signet NIP-46/management: unauthenticated senders get signed replies and audit rows with n | P3, idle 14d |
| | `qe8yy` | 3 | bug | 14 | 14 | Signet backup: off-host upload recorded without read-back verification | P3, idle 14d |
| | `95xkd` | 3 | task | 14 | 14 | Signet release: supply-chain pin hardening (actions SHAs, host package pins in check-relea | P3, idle 14d |
| | `mnr6a` | 3 | bug | 14 | 14 | Signet: secret-bearing JSON parse trees and NIP-46 params freed without wiping | P3, idle 14d |
| | `pr0jv` | 3 | task | 14 | 14 | Signet deploy: daemon-writable /opt/signet/config holds root-consumed deploy.env and Caddy | P3, idle 14d |
| | `6dx4o` | 3 | bug | 14 | 14 | Signet NIP-46: connect consumes secret and binds before deny-list refusal | P3, idle 14d |
| | `u6v55.68` | 3 | bug | 14 | 14 | Investigate modal GtkMessageDialog retained between ui-layout cases | P3, idle 14d |
| | `prqu.17` | 3 | feature | 56 | -1 | nostr-session-relayd: enforce retention_* keys from session-relay.conf (flip SessionRelay1 | P3, idle -1d |
| | `tumh` | 3 | task | 56 | -1 | NIP-07 bridge: verify Flatpak Firefox (WebExtensions portal) + Epiphany native messaging | P3, idle -1d |
| | `8rxk` | 3 | feature | 109 | -1 | nostrdb retention/eviction policy | P3, idle -1d |

## CLOSE (24)

| Verdict | Bead | P | Type | Age d | Idle d | Title | Why |
|---|---|---|---|---|---|---|---|
| | `mi3g` | 3 | task | 110 | 110 | AppImage follow-ups: glibc 2.39 baseline (build in 22.04 container), arm64, pinned tools,  | review nit/follow-up idle 110d |
| | `037i` | 3 | task | 59 | 59 | [B5-NIP-05 follow-up] JIT enrollment policy for NIP-05 identifiers | review nit/follow-up idle 59d |
| | `i7kv` | 3 | task | 55 | 55 | libmarmot adopted profile follow-ups: marmot-gobject wrapper, GI ergonomics, engine suppor | review nit/follow-up idle 55d |
| | `2v57` | 3 | task | 55 | 55 | nostr-dispatcher NIP-89 follow-ups: fallback-kind suggestions, query batching, kind-5 inva | review nit/follow-up idle 55d |
| | `qp24.4.11` | 3 | task | 54 | 54 | Relay scope: follow-up REQ on the same connection (inbox paging without reconnect and re-A | review nit/follow-up idle 54d |
| | `ctks` | 3 | bug | 53 | 53 | GhAuthPolicy lows: self-copy status stays 'Sending…' when its AUTH prompt is queued behind | review nit/follow-up idle 53d |
| | `k3pb` | 3 | task | 53 | 53 | Groundhog W16 addendum nits: .onion group joined earlier retries silently after leaving To | review nit/follow-up idle 53d |
| | `bhmu` | 3 | task | 53 | 53 | Groundhog forget: test key-before-unlink order and explain quit during a forget (W13b non- | review nit/follow-up idle 53d |
| | `lkn7` | 3 | chore | 52 | 52 | MDK interop harness nits: pin actions/images by SHA, rename MARMOT_ERR_NIP44, doc comment  | review nit/follow-up idle 52d |
| | `hg1n` | 4 | task | 55 | 55 | apps/gnostr test_plugin_publish_ack: refused-port case can now expect the connect-time fai | P4 idle 55d |
| | `1b4j` | 4 | task | 55 | 55 | nips/nip29: parse/build NIP-51 kind:10009 simple-group lists | P4 idle 55d |
| | `tfgp` | 4 | task | 55 | 55 | Extract caller identity shared by nip55l signer_caller.c and wallet agent nwa-caller.c | P4 idle 55d |
| | `41wr` | 4 | chore | 55 | 55 | gnostr-signer-daemon: Windows named-pipe NIP-5F handler bypasses the approval gate (dead c | P4 idle 55d |
| | `jy0b` | 4 | task | 55 | 55 | nostr-gtk note card: API to disable actions with a reason tooltip (read-only mode) | P4 idle 55d |
| | `7kaa` | 4 | task | 55 | 55 | nostr-seal-gtk: Publish button (Blossom + kind 1063) | P4 idle 55d |
| | `ei4y` | 4 | task | 53 | 53 | Groundhog: own sent photos after a restart need a click (served from the cache) | P4 idle 53d |
| | `5595` | 4 | bug | 52 | 52 | GNostrSubscription: keep a relay's CLOSED reason when the backlog ceiling trips while drai | P4 idle 52d |
| | `z1dq` | 4 | task | 51 | 51 | libmarmot: held branch message of an account's second leaf is decrypted again each time | P4 idle 51d |
| | `yrdm` | 4 | task | 51 | 51 | Groundhog: delete orphaned Blossom blobs (resealed sends, failed or removed group pictures | P4 idle 51d |
| | `ish9` | 4 | feature | 51 | 51 | Groundhog: several files in one encrypted group message, and a caption | P4 idle 51d |
| | `g5zw` | 4 | task | 51 | 51 | Groundhog: legacy (MIP-01) group images are neither shown nor set | P4 idle 51d |
| | `d19g` | 4 | task | 51 | 51 | libmarmot: group_event_created_at rows outlive their group | P4 idle 51d |
| | `9ymkz` | 4 | feature | 23 | 23 | libhanami: GRASP-05 archive/mirror announcement workflow (future) | P4 idle 23d |
| | `prjb` | 4 | feature | 55 | -1 | gnostr nip29-groups UI: show pinned events (39005), subgroup parent/children, banner; admi | P4 idle -1d |
