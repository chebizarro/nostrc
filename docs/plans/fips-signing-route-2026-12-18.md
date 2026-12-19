# FIPS signing route for Signet and Grotto: Plan

Status: plan only, 2026-12-18. No code, builds or tests were run for this document. Task tracking for execution belongs in beads (`bd`), not in this file.

## 1. Summary

Add an opt-in route that carries NIP-46 signing over FIPS streams. Signet (`signet/`) and the Grotto daemon's bunker (`apps/grotto/`) accept requests on an embedded `libfipsnode` listener, and any nostrc app can send requests to a bunker over FIPS through a small reusable C adapter.

**Answer to "should this be a new client/signer module?"** Yes to a new module, no to a new signer. Add one optional plain-C transport adapter, `nostr_nip46_fips`, inside `nips/nip46/`. It serves both sides (listener for the two bunkers, dialer for clients). It is not a second signer and not a new GObject signer class: authorization, pairing, custody and the signer gate stay where they are. The adapter needs two narrow, transport-neutral seams in the NIP-46 core, one on the client's event exchange and one on the bunker's event ingress and reply delivery. Existing relay pairing, subscriptions and local signing routes are unchanged.

The wire is the existing format used by Meshign (the iOS FIPS signer at <https://meshign.app>), Amber's mesh bunker and the `fips-signer-kit` client libraries, so Grotto interoperates with them: a plain WebSocket over a FIPS TCP stream, speaking a small NIP-01 subset that carries ordinary signed, NIP-44-encrypted NIP-46 events (kind 24133). Pairing links are `bunker://<signer>?fips=<node-npub>&fips_port=<port>&secret=…`. FIPS authenticates the network peer. The verified NIP-46 event author still determines pairing, permissions, replay scope and Signet's bound custody.

## 2. Decisions

### Fixed by the user (2026-12-18)

| Topic | Decision |
|---|---|
| Roles | Signet and Grotto both serve over FIPS, plus a reusable client module for other nostrc apps. |
| FIPS surface | Embed the node in-process with `libfipsnode` (`fipsd/include/fips/node.h`). Not `libfipsnative`, not plain sockets over the TUN. |
| Wire protocol | Grotto over FIPS must match Meshign's wire format so the two interoperate (follow-up, 2026-12-18). Section 4.1. |
| Identity and auth | Plan to recommend (section 4.1). |

### Recommended by this plan

| Topic | Decision | Most plausible alternative, and why it was rejected |
|---|---|---|
| Wire for Signet and the client | The same Meshign-compatible door wire as Grotto, because one adapter serves all three. | A nostrc-only line protocol (one RPC per stream with a delivery receipt), which was this plan's first draft. Rejected: it would not interoperate with Meshign or `fips-signer-kit`, and two wire formats would double the adapter. A plaintext JSON-RPC wire keyed on the mesh peer npub (the NIP-5L shape) remains rejected: it conflates two credentials and in Signet lands on the unbound custody path that fenced identities refuse (`signet/docs/WRITER_EPOCH_CUTOVER.md:62-65`). |
| WebSocket implementation | A small bounded RFC 6455 codec inside the adapter. | libwebsockets `lws_adopt_socket`. Rejected: its service loop does not fit one worker per stream fd, and it is optional in Signet's Meson build. |
| Identity | The FIPS node key is a separate network identity. NIP-46 authorization is unchanged. The mesh peer npub is used for connection limits and audit context only. | Treat the mesh peer npub as the NIP-46 client. Rejected for the same reasons as above, and because a mesh key would then silently become a signing credential. |
| Addressing | Meshign's link form: `fips` and `fips_port` query parameters on the `bunker://` link. Default port 4846. | A separate `fips://<npub>:<port>` endpoint beside an unchanged `bunker://` link (this plan's first draft). Rejected: Meshign and `fips-signer-kit` parse and emit the `fips=` form. Putting a `fips://` URL in `relay=` remains rejected: it feeds a non-relay endpoint into existing relay consumers. |
| Module home | Optional target `nostr_nip46_fips` under `nips/nip46/`, plain C, no GLib. | A GObject module in `nostr-gobject`. Rejected: Signet must not gain a GObject dependency, and the wrappers do not need to change. |
| Grotto host | Only the D-Bus name-owning `grotto-daemon` embeds a node. The GUI never does. | Node in the GUI process. Rejected: one node per process, and the bunker already runs in the daemon. |
| Grotto node lifetime | One node for the life of the daemon process, created lazily on the first enabled bunker run. Each bunker run owns only its listener. | A node per bunker run. Rejected: `bunker_service_start()` stops any existing run first (`bunker_service.c:683`) and an empty relay list stops the bunker (`:1069-1070`), so every restart or relay edit would destroy and re-create the node and need replacement-overlap handling. |
| Grotto configuration | Environment variables on the daemon for this release. No GTK widgets, GSettings key or `bunker.ini` field. | Settings UI and `bunker.ini`. Deferred, see open question 1. |

## 3. Current state

### 3.1 FIPS in this repository

- `fipsd/` is the in-tree C implementation. Top-level option `BUILD_FIPS` (`CMakeLists.txt:298`, default ON). Grotto documents building with `-DBUILD_FIPS=OFF` (`apps/grotto/README.md:218`).
- `libfipsnode` is the embedded node library: sources `fipsd/src/embed/`, public header `fipsd/include/fips/node.h`, build `fipsd/cmake/FipsNode.cmake` (included from `fipsd/CMakeLists.txt:106-108`).
  - Version 0.2.0, Unreleased (`FipsNode.cmake:26`, `VERSION_MANIFEST.md:410`). `FIPS_NODE_ABI_VERSION` is `6u` (`node.h:88`). `FIPS_NPUB_MAX` is `64u` (`node.h:93`).
  - Targets: `fipsnode` (shared, `FipsNode.cmake:73`) and `fipsnode_static` (imported static archive, `:125`). pkg-config files `libfipsnode.pc` and `libfipsnode-static.pc` are generated and installed (`:241-258`); the static form defines `FIPS_NODE_STATIC`.
- Embed API (`node.h`):
  - Lifecycle: `fips_node_config_new/free`, `_set_yaml`, `_set_secret_key` (32-byte key, overrides YAML identity; ephemeral identity if neither is set), `_set_state_dir`, `_set_log`, `_set_workers`, `_set_stop_bounds`, then `fips_node_create/start/stop/destroy` (`:124-192`).
  - Status and peers: `fips_node_status_get`, `fips_node_peer_status/add/remove/connect` (`:267-363`).
  - Events: `fips_node_event_fd` is level-triggered and usable with poll or GLib; drain `fips_node_next_event` until `EAGAIN` (`:449-453`).
  - Streams (`:455-505`): `fips_stream_connect(node, npub, port, timeout_ms, &fd)`, `fips_stream_listen(node, port, &listener)`, `fips_listener_fd`, `fips_stream_accept(listener, timeout_ms, &fd, npub, ipv6)`, `fips_listener_close`. Descriptors are ordinary connected `SOCK_STREAM` fds owned by the caller. `fips_stream_accept` reports the remote npub as "the authenticated identity of the session the connection arrived on", or empty when the node cannot name it. One accepting caller at a time (`EBUSY` otherwise).
  - Rules: failures return positive errno values, not `errno`. Calls are thread-safe except config construction. Destroy and listener-close must not race other calls on that handle. Log callbacks must not call into the library. **Only one node may exist per process.** The library owns its scheduler threads. A peer reset reads as end of stream. On macOS do not block in `recv()` under `SO_RCVTIMEO`. On Linux the host's own writes need `MSG_NOSIGNAL`; `SO_NOSIGPIPE` is set where it exists. `fips_stream_connect` has no per-call cancel handle.
  - Not available when embedded: TUN, control socket, native datagram API, DNS responder, privilege drop, reload, log file. `node.h` has no public datagram API.
- `fipsd/examples/fipsnode/exchange.c` demonstrates readiness-driven, deadline-bounded POSIX I/O between two embedded nodes in separate processes, with explicit UDP transport and static peers.
- `fipsd/include/fips-native-client.h` (`libfipsnative`) is the client for a running daemon's datagram API. Not used here.
- Prior art: beads `n64iq` (+ `.1`–`.12`) and `28k61` are closed. Design note `docs/designs/fips-embedded-ipv6-spike-2026-12-11.md`. Plan `docs/plans/fips-open-issues-2026-12-11.md:61-66` (Track C, embeddable FIPS for metadesk). No existing design covers FIPS together with Signet, Grotto or NIP-46.
- **This plan uses only the in-tree C implementation (`fipsd/`, `libfipsnode`). No Rust code is built or linked.** The Rust project `jmcorgan/fips` (sibling root `fips`, v0.6.0) is the upstream the C code is a port of. `libfips-core/UPSTREAM.md` pins the C implementation's wire-compatibility baseline to upstream commit `6e44e88`. Upstream states that its protocol and APIs are not yet stable.

### 3.2 NIP-46 core and wrappers

- `nips/nip46/` is declared 0.2.2, Unreleased (`nips/nip46/CMakeLists.txt:10`, `VERSION_MANIFEST.md:429`). The core is `nostr_nip46_core`, a static library (`CMakeLists.txt:21`) built from `nips/nip46/src/core/nip46_session.c`, `nip46_envelope.c`, `nip46_msg.c`, `nip46_uri.c`. An optional GLib layer `nostr_nip46_glib` lives in `nips/nip46/src/glib/` (`CMakeLists.txt:40`). Tests are in `nips/nip46/tests/` with `nips/nip46/TestInventory.cmake`.
- Client (`nip46_client.h`): `nostr_nip46_client_connect()` configures the session; `connect_rpc` performs pairing. The client has rate limiting, request deadlines (`_opts`), cancellation, async calls and persistent relay state. Error class `NOSTR_NIP46_RPC_ERR_TRANSPORT` exists (`:163`).
  - **No public non-relay exchange seam is visible.** `nostr_nip46_client_test_ingest_plaintext` (`nip46_client.h:375-388`) is explicitly test-only and begins after response authentication. It is not the seam.
- Bunker (`nip46_bunker.h`):
  - Request-aware deferred API: `nostr_nip46_bunker_set_request_handler`, request accessors including `_request_client`, `_request_event_id`, `_request_created_at`, completion by `nostr_nip46_bunker_request_complete` and `_complete_full` (`:47`) with a `NostrNip46PublishNotify(int accepted, void *data)` callback. Enqueue success transfers `data` to the notify; failure does not.
  - `nostr_nip46_bunker_handle_cipher` (`:59`) is **not** the seam. Its contract says direct callers must authenticate the outer event themselves and that "Direct requests have no event ID; use relay delivery for replay-safe adapters." Grotto needs the event ID for durable replay protection, and deferred completion needs a reply destination other than a relay.
  - `nostr_nip46_bunker_request_relay` (`:86`) returns the relay URL of the authenticated delivery, `NULL` for direct-cipher callers.
  - The comment "Install handlers/transport before listen" (`:27`) does not imply an interchangeable transport.
- URIs (`nip46_uri.h:12-23`): `bunker://` with `relay` and `secret`; `nostrconnect://` adds `perms`, `name`, `url`, `image`. `NostrNip46BunkerURI` has no field for FIPS parameters, and how the parser treats unknown query keys has not been checked.
- Bunker link construction: Signet builds `bunker://` strings by hand in `signet/src/key_store.c:625, :773, :1312`. The core has `nostr_nip46_bunker_issue_bunker_uri` (`nip46_bunker.h`). Where Grotto builds its offers was not located.
- WebSocket support in-tree: libnostr requires libwebsockets (`libnostr/CMakeLists.txt:44`), Grotto uses libsoup (`apps/grotto/CMakeLists.txt:55`), and Signet's Meson build treats libwebsockets as optional (`signet/meson.build:174`). Nothing in-tree runs a WebSocket over an already-connected fd.
- GObject wrappers (`nostr-gobject`, 3.1.1): `GNostrNip46Client` owns the session, forwards calls and exposes it through `gnostr_nip46_client_get_session()` (`nostr_nip46_client.h:180`). `GNostrNip46Bunker` exposes `gnostr_nip46_bunker_get_session()` (`nostr_nip46_bunker.h:131`) and `gnostr_nip46_bunker_handle_cipher()` (`:117`). The bunker wrapper queues requests to its construction `GMainContext`, caps queued deliveries at 256 and fences them on stop.

### 3.3 Signet

- Relay path: `signet_on_relay_event()` (`signet/src/signetd_main.c:541`) passes a relay event view to `signet_nip46_server_handle_event()` (`signet/src/nip46_server.c:614`, declared `signet/include/signet/nip46_server.h:136`). That function takes the remote-signer pubkey and secret, `client_pubkey_hex`, `ciphertext`, `created_at`, `event_id_hex` and `now`. It has neither a complete event to verify nor a per-request reply destination.
- Custody: the relay path uses bound calls keyed on the authenticated NIP-46 client, `signet_key_store_with_bound_key` (`nip46_server.c:967`) and `signet_key_store_crypt_bound` (`:997`). Replies are published through `signet_relay_pool_publish_tracked` (`:459`) and `signet_relay_pool_publish_reply` (`:1171`).
- The daemon attaches the live deny list and the bound and unpaired replay caches to one server instance.
- NIP-5L is the stream-transport precedent for structure only:
  - API: `SignetNip5lServerConfig` borrows `keys`, `policy`, `store`, `challenges`, `audit`, `fleet`, `relays` plus `socket_path` (`signet/include/signet/nip5l_transport.h:25-60`); lifecycle `signet_nip5l_server_new/start/stop/free` (`:73-115`).
  - Wiring: started when `cfg.nip5l_enabled` (`signetd_main.c:1121-1142`), stopped and freed at `:1293-1297`.
  - Threading: the GLib main loop accepts; `nip5l_on_incoming` spawns a detached `GThread` per connection (`nip5l_transport.c:445-508`); stop shuts down client sockets and waits for threads to drain (`:599-629`).
  - Framing: `nip5l_read_line_bounded`, newline-delimited JSON with a 1 MiB cap (`:354-389`).
  - Authorization: `nip5l_handle_message` (`:391-420`) authenticates the connection itself (`get_challenge` `:184-219`, `signet_auth_verify` `:221-240`) and uses unbound signing and legacy crypt calls (`signet_key_store_with_signing_key(..., NULL, ...)` `:284-286`, `signet_key_store_crypt_legacy` `:307-315`). **Do not reuse this handler.**
  - `signet/docs/WRITER_EPOCH_CUTOVER.md:62-65`: D-Bus, NIP-5L and SSH-agent have no authenticated NIP-46 client and reject fenced identities.
- Configuration: `[nip5l]` keys parsed at `signet/src/signet_config.c:457-461`, env overrides at `:646-649`, example at `signet/signet.conf.example:129-131`. Restart-only reload comparison lives in `signet/src/config_reload.c` (`reload_warn_restart_only`, `:54`). Protected secret readers are `signet_secret_input_resolve` and `signet_secret_input_file` (`signet/src/secret_input.h:6-8`).
- Build: Signet has CMake (`signet/CMakeLists.txt`) and standalone Meson (`signet/meson.build`, options in `signet/meson_options.txt`). Meson consumes prebuilt monorepo CMake outputs through `nostrc_build_dir` and `signet_require_in_tree_libs`, including `nips/nip46/libnostr_nip46_core.a` (`meson.build:93-109`). The shipped image builds `signetd` and `signetctl` with CMake (`signet/Dockerfile:21-27`) and runs the Meson test suites (`:43-51`). Test parity is checked by `signet/tests/check_test_parity.sh`.
- Version 0.10.0 declared, latest release `signet-v0.10.0-rc.6` (`VERSION_MANIFEST.md:453`). Sources: `signet/meson.build`, `SIGNET_VERSION` (`signetd_main.c:104`), `SIGNETCTL_VERSION` (`signetctl_main.c`), `signet/CMakeLists.txt`.
- Launch scope (`signet/README.md`): one Linux/amd64 daemon in a container; D-Bus, NIP-5L and SSH agent are outside the container launch baseline and disabled by default.

### 3.4 Grotto

- `apps/grotto/daemon/main_daemon.c`: `on_bus_acquired()` (`:46`) creates `GrottoControl` and `BunkerService` (`bunker_service_new()` at `:70`). `on_name_acquired()` (`:109`) starts the bunker through `grotto_control_start_bunker()` (`:118`). `on_name_lost()` is at `:122`. NIP-5F IPC starts only when `NOSTR_SIGNER_ENDPOINT` or `NOSTR_SIGNER_SOCK` is set.
- `apps/grotto/src/bunker_service.c`:
  - `transport_ready()` (`:648`) installs the persisted NIP-46 transport key and connects `GNostrNip46Bunker::request`.
  - `request_received()` (`:387`) performs freshness, method, pairing, replay and policy checks, then builds the caller with `signer_caller_for_nip46(client)` (`:539`) and submits to `signer_gate_submit_full()` with `SIGNER_TRANSPORT_NIP46`.
  - Durable replay state: `bunker-seen.ini` under the user config dir (`:589`).
  - Connect acknowledgement: `connect_delivered()` (`:273`) records pending admission before replying. `AckDelivery` (`:204`), `ack_published()` (`:240`) and `ack_on_owner()` (`:212`) confirm it through the persistence callback only after a successful delivery notification. Completion calls `nostr_nip46_bunker_request_complete_full(..., ack_published, delivery)` (`:264-265`).
  - Relay removal loop cancels requests whose `nostr_nip46_bunker_request_relay()` matches the removed relay (`:1087-1103`).
  - `signer_gate_connection_closed(principal)` is called at `:789`.
- Shared gate: `nips/nip55l/src/glib/signer_gate.h:31-32` defines `SIGNER_TRANSPORT_DBUS`, `_NIP5F`, `_NIP46`, `_MANAGEMENT`; `signer_gate_submit_full` at `:71`. Caller identities in `signer_caller.h`.
- Build: `APP_SIGNER_BUILD_GUI`, `APP_SIGNER_BUILD_DAEMON`, `APP_SIGNER_BUILD_TESTS`; `grotto_bunker_core` owns `bunker_service.c`; `grotto-daemon` includes `main_daemon.c`, `uds_sockd.c`, `ipc.c` (`apps/grotto/CMakeLists.txt:40-48, 358-387`). `apps/grotto/meson.build` builds the GUI executable only (`:270`), not the daemon, so the FIPS route is CMake-only for Grotto.
- Settings: durable bunker state in `grotto/bunker.ini` (`apps/grotto/DAEMON_DEPLOYMENT.md:137`); relay controls in `data/ui/page-settings.blp` and `src/ui/page-settings.c`.
- Tests: `apps/grotto/tests/test-bunker.c`, `test-bunker-e2e.c` with the in-process relay fixture `bunker_test_relay.c/.h`.
- Version 0.1.3 declared (full `0.1.3-alpha1`), latest release `grotto-v0.1.1-alpha1` (`VERSION_MANIFEST.md:426`). Sources: `apps/grotto/CMakeLists.txt:2`, `apps/grotto/meson.build`.

### 3.5 Other libraries considered

- `nips/nip5f/include/nostr/nip5f/nip5f.h:71`: `nostr_nip5f_serve_connection(int fd, …)` serves an already-connected fd. Useful as an ownership precedent; not an authorization model or wire protocol to reuse.
- App-side route selection (`apps/gnostr/src/ipc/gnostr-signer-service.h`, Groundhog's `gh-nip46-session.h`) is not changed in this plan and was not read in detail.
- Linkage: `nostr_nip46_core` is a static library. The shared `nostr_gobject` library embeds it through `nostrc_link_archives` (`nostr-gobject/CMakeLists.txt:276-283, 335`), and `grotto_bunker_core` links both `nostr_gobject` and `nostr_nip46_core` (`apps/grotto/CMakeLists.txt:385-389`). Grotto already calls core functions directly on wrapper-created sessions (for example `nostr_nip46_bunker_request_complete_full` at `bunker_service.c:264`), so this arrangement is in production today, but which copy of the core those calls bind to has not been established.
- Signet serves one remote-signer identity per daemon: `signet_on_relay_event` passes `cfg->remote_signer_pubkey_hex` (`signetd_main.c:541-553`). The stream entry point therefore has a single expected recipient.

### 3.6 Extraction points not yet inspected

The public boundaries above are established. The internal extraction points are not, and work item W0 exists to confirm them before any code moves:

- where the NIP-46 core validates event signature and recipient today, and which client paths decrypt and correlate responses (persistent and one-shot);
- where the core bunker builds deferred requests and signed replies;
- every place Signet builds, enqueues and observes replies (known call sites: `nip46_server.c:459`, `:1171`);
- lock order between Signet's relay callback and the store, and whether anything in Signet's request decision path needs main-loop iteration or a synchronous invoke;
- the state and locks the core bunker session touches during relay ingress, which decides whether concurrent stream ingress needs a new lock and where (section 4.4);
- which copy of `nostr_nip46_core` owns wrapper-created sessions and how new core symbols bind from `grotto_bunker_core` and from client apps (section 3.5);
- whether `gnostr_nip46_client_connect_to_bunker()` accepts a `bunker://` URI with no relay hints;
- how `nostr_nip46_uri_parse_bunker` treats unknown query keys, and where Grotto builds bunker offers;
- whether the core client already accepts only `"ack"` or the echoed secret as a successful `connect`;
- whether Grotto's and Signet's freshness windows accept what a `fips-signer-kit` client sends (it stamps requests with its own clock; Meshign allows 120 seconds of skew);
- whether `fips_stream_accept` names a peer that connects from a TUN-mode FIPS Node (section 4.1, identity);
- whether the in-tree C `fipsd` forms a mesh session with the `btcforplebs/fips` fork that FIPS Node and the kit's built-in engine (fips-mesh 0.5.4) run. The C implementation is wire-compatible with upstream `jmcorgan/fips` at commit `6e44e88` (`libfips-core/UPSTREAM.md`); whether the fork has diverged from that at the mesh protocol level is not known. This is a precondition for any interoperability and is unproven;
- what Grotto does today when a relay never accepts a connect reply (pending admission lifetime, and whether a retried `connect` from the same client with the same offer secret is accepted; the offer is marked consumed at `bunker_service.c:292`).

## 4. Design

### 4.1 Wire protocol, addressing and trust

**The wire is the existing "FIPS bunker door" format used by Meshign, not a new one.** Meshign (iOS), Amber's mesh bunker (Android) and the `fips-signer-kit` client libraries (Swift and Kotlin) already share one contract. Matching it lets `fips-signer-kit` apps sign with Grotto, and lets nostrc apps sign with Meshign. The shared adapter speaks it on both the listening and dialling side, so Signet gets the same wire (open question 5 if you want Signet to differ).

Sources, read on 2026-12-18 and pinned because the project is a self-described beta that is still changing:

- `btcforplebs/fips-signer-kit` at `38ce7be`: `docs/CONTRACT.md` (the contract both client libraries keep), `Sources/FipsSignerKit/Wire.swift`, `vectors/links.json`.
- `btcforplebs/meshign` at `7953c5c`: `Clave/Fips/Door/FipsBunkerDoor.swift` (the signer side), `Clave/Fips/FipsPairing.swift`.

It still carries ordinary signed, NIP-44-encrypted NIP-46 events, so the authorization reasoning is unchanged: the event author, not the mesh peer, is the principal.

**Transport**

- A plain WebSocket (RFC 6455, `ws://`, no TLS; FIPS encrypts the path) over a FIPS TCP stream to the signer node's mesh port.
- Clients open `ws://<node-npub>.fips:<port>` with request target `/`. An embedded node dials the same thing with `fips_stream_connect(node, npub, port, …)`; `node.h` states the TCP is byte-identical to a TUN-mode peer's, so either end may be a TUN-mode node such as the iOS FIPS Node app.
- Text frames, one NIP-01 message per frame. The connection is long-lived and carries many requests.

**The door speaks a NIP-01 subset. It is not a relay: nothing is stored or forwarded.**

| Client sends | Door answers |
|---|---|
| `["REQ", <sub>, {"kinds":[24133], "#p":[<client-pubkey>], "since": <now-10>}]` | `["EOSE", <sub>]` at once. Too many subscriptions: `["CLOSED", <sub>, "error: too many subscriptions"]`. Malformed: `["NOTICE", "invalid: REQ"]`. |
| `["EVENT", <request event>]` | `["OK", <id>, true, ""]` for every well-signed, fresh, first-seen kind 24133 event, **whether or not** its `p` tag names an identity this signer holds, so the door is not an oracle for which keys it signs for. Events addressed elsewhere are dropped after the OK. |
| | `["OK", <id>, false, <reason>]` with these reasons: `blocked: this is a NIP-46 signer, not a relay` (kind is not 24133), `invalid: created_at too far from now`, `duplicate: already taken`, `rate-limited: too many requests in flight`, `invalid: bad signature`. |
| `["CLOSE", <sub>]` | Subscription removed, no answer. |
| `["AUTH", …]` | `["OK", <id>, true, ""]`. Tolerated, confers nothing. |
| Anything else, or not JSON | `["NOTICE", "unsupported: …"]` or `["NOTICE", "invalid: not a NIP-01 message"]`. |

Replies are delivered as `["EVENT", <sub>, <response event>]`.

**Reply routing: the proof rule.** A fresh, signature-verified kind 24133 event earns connection proof only after final host admission. Deferred ingress is not proof; a final `NOT_FOR_US` does not change quotas, claim held replies, or route a reply. The wire `OK` decision is unchanged. For an already-paired author, the host ordinarily admits FIPS requests only when the pairing records `fips` and its authenticated mesh npub matches. An authorized new pairing may replace the pin. Older unmarked bindings count as `relay`; FIPS refusals do not spend shared replay admission, and the relay remains usable for FIPS-paired clients.

A REQ alone gets nothing. Replies route only to proved connections from the same mesh peer as the admitted request. Replies without a match are held for 120 seconds (at most 64); on reconnect, the subscription's `since` has a 60-second allowance for held replies. This does not authenticate the first pairing to an intended mesh node: an observer that can deliver the very first `connect` may still get its own node pinned, visibly locking out the intended node.

**Event rules**

- Request: kind 24133, signed by the client key, a `p` tag naming the signer, content is NIP-44 v2 of `{"id","method","params"}`. Request ids are 128-bit random, 32 hex characters.
- The client uses a response only when all of these hold: it arrives as `["EVENT", <sub>, ev]` for its own subscription; `ev.kind == 24133`; `ev.pubkey` is the signer key from the link; the id is the NIP-01 hash and the signature verifies; a `p` tag names the client; the content decrypts as NIP-44 v2; and the JSON `id` is one it sent. Anything else (`OK`, `EOSE`, `NOTICE`, a failing reply) is skipped, never an error by itself.
- **NIP-44 v2 only.** NIP-04 payloads (`?iv=`) are dropped unread, with no fallback. `auth_url` results are skipped.
- `connect` is `["connect", [<signer-hex>, <secret or "">]]` and the client accepts only `"ack"` or the secret echoed back. The secret is single-use. After a good connect the client stores the link without its secret.
- Freshness: Meshign refuses requests more than 120 seconds from its clock. Grotto and Signet keep their own freshness windows; W0 confirms neither rejects what a `fips-signer-kit` client legitimately sends.

**Sizes** (these are interoperability limits, not local preferences)

- Clients refuse to send request plaintext over 65,535 bytes (the NIP-44 v2 limit) or a frame over 65,536 bytes, and close the connection on an inbound frame over 131,072 bytes.
- So the door must accept frames of at least 65,536 bytes and must never send a frame over 131,072 bytes. A response that would exceed it is replaced by a NIP-46 error response.
- Meshign's door accepts up to 512 KiB; the nostrc client keeps to the 65,536-byte outbound limit so it also works with Amber's door, which takes 64 KiB.

**Timing**

- Clients wait up to 120 seconds for the first `connect` answer (the signer may be a phone waking up) and 60 seconds for every later call. A user approval in Grotto that takes longer than that reaches a client that has stopped waiting.
- Timeout and socket close are distinct client errors.

**The link**

```
bunker://<signer-hex>?fips=<node-npub>&fips_port=<port>&secret=<secret>
```

| Part | Rule (from `CONTRACT.md` section 1) |
|---|---|
| scheme | `bunker://` or `bunker:`; surrounding spaces trimmed |
| signer | 64 hex characters, lower-cased on read |
| keys | case-insensitive, percent-decoded before comparison |
| `fips` | exactly one, a 63-character `npub1…` |
| `fips_port` | at most one, digits only, 1–65535. A present but bad port breaks the link. No port means 80. |
| `fips_addr` | older form, at most 4 literal private or mesh addresses. Parsed and validated so an old link is accepted and a hostile one is refused, but never dialled. |
| address or port | at least one of the two |
| `secret` | optional |
| `relay` | ignored by FIPS clients |
| bad escape | breaks the link, never a crash |

- Three outcomes, each with vectors in `vectors/links.json`: valid; broken (names a FIPS key but breaks a rule, refused as a whole, and its `relay=` is never used); not a FIPS link.
- Meshign's signer port is 4846. Grotto and Signet use 4846 by default; the link always carries the port.
- Grotto and Signet emit one link with both `relay=` and `fips=` parameters when both routes are up. FIPS clients ignore `relay`; relay clients ignore the `fips` keys. W0 confirms the second half against nostrc's own parser and notes it as untested for third-party relay clients.
- This reverses the earlier draft, which kept the URI untouched and used a separate `fips://` endpoint. The `bunker://` parser and builder in `nip46_uri.h` now change (additively).
- Never log the link, the secret, plaintext, keys or ciphertext. Logs may carry an 8-character prefix of a pubkey or npub.

**What this wire does not give, compared with the earlier draft**

- There is no delivery receipt. "Delivered" means the reply frame was written to a connection that proved the client. A write to a TCP stream is weaker evidence than a relay `OK` or an explicit receipt; Grotto's confirm-on-delivery for new pairings uses it anyway (section 4.6), which is the same evidence Meshign has.
- Neither a timeout nor a disconnect proves that a signing operation did not run.

**Out of scope**

- `meshign://connect?client=…` (Meshign's app-initiated pairing link) and `nostrconnect://` over FIPS. Meshign itself refuses `nostrconnect://`.
- Meshign's "park wire" between the Meshign app and the FIPS Node app. It is internal to the phone and invisible on the mesh.

**Identity and threat model**

- Reject an accepted stream with no authenticated peer npub. Never infer a peer from its IPv6 address or a claimed JSON field. W0 confirms that streams from a TUN-mode FIPS Node peer arrive named; if they do not, this rule blocks interoperability and must be relaxed to "unnamed peers share one low connection quota".
- Use the mesh peer for connection limits and audit context only. Meshign's door has no mesh identity at all, so this is strictly more than the reference does.
- A named peer may carry an event from a different NIP-46 author, just as an intermediary can deliver a signed event on the relay route. The mesh identity confers no signing rights and does not scope replay.
- Use existing FIPS peer ACLs (peer ACL files under the node's state directory) for optional network admission. Add no app-level peer-to-client mapping.
- A compromised mesh key alone does not convey a pairing, but can expose route metadata and enable connection load.
- A compromised NIP-46 client key retains the authority of its existing grants. This route is not a second factor.

### 4.2 Shared adapter `nostr_nip46_fips`

Location and shape:

- Public header `nips/nip46/include/nostr/nip46/nip46_fips.h`, POSIX implementation under `nips/nip46/src/fips/` (door server, door client, WebSocket codec).
- Optional plain-C target `nostr_nip46_fips`. Depends on the NIP-46 core and the shared `fipsnode` library.
- Owns: the WebSocket codec, the door's NIP-01 subset, connection and subscription state, the proof rule and held replies, size and rate limits, transport error conversion.
- Does not own: a process singleton, pairing state, a key store, relays, or a GLib context. Both daemons and C or GLib clients can use it without adding a GObject dependency to Signet.

WebSocket codec:

- A small bounded RFC 6455 implementation over the stream fd: HTTP/1.1 upgrade handshake (server and client roles), text frames, client-to-server masking, fragmentation reassembly up to the message cap, ping/pong, close. Binary frames are accepted as UTF-8 text on receive (the Swift client tolerates both); the adapter always sends text.
- Rejected alternative: adopting each fd into libwebsockets (`lws_adopt_socket`). libwebsockets runs its own service loop, which does not fit one worker per stream fd, and Signet's Meson build treats it as optional (`signet/meson.build:174`). libsoup is GLib-only and so unusable in the plain-C adapter.
- Because this parses untrusted bytes from any mesh peer, it gets its own unit tests and a fuzz target.

The reply sink the listener hands to its ingress callback is the core's transport-neutral `NostrNip46ReplySink` (section 4.4). The adapter implements it; the core and Signet consume it without including FIPS headers.

Operations (all additive):

| Operation | Contract |
|---|---|
| `nostr_nip46_fips_client_attach(session, running_node)` | Synchronous local configuration only. Borrows the running node; the endpoint (node npub and port) comes from the `fips` and `fips_port` fields of the `bunker://` link given to `nostr_nip46_client_connect()`. Install once on a fresh client session, before that call. Never dials or selects a relay. The node owner must stop and drain the session before destroying the node. |
| `nostr_nip46_fips_listener_start(running_node, port, ingress, user_data, out_listener)` | Opens the FIPS listener and starts its accept worker. For each well-formed, signature-verified, fresh, first-seen kind 24133 event the adapter has already answered `OK true`; it then calls the ingress callback on a connection worker with borrowed event bytes, the authenticated mesh peer, and a retainable per-request reply sink. The callback's return says whether the event was addressed to this signer and, if so, whether its author is a paired client (section 4.8). The daemon owns callback data until stop returns. |
| `nostr_nip46_fips_listener_stop(listener)` / `…_free(listener)` | Stops admission, closes connections, fails outstanding and held deliveries, wakes and drains workers, releases the listener. Stop is idempotent; free also stops. A retained sink can outlive stop, but it is then terminal and references no live fd, listener or node. |

Division of checks between adapter and host: the adapter verifies the outer event (kind, id, signature, clock skew, duplicate id) because the door must answer `OK` before the host is involved, and it uses the core's verified-event helper to do so. The host still performs its own freshness, replay, pairing and policy checks; the adapter's duplicate set is a transport courtesy, not the replay defence.

### 4.3 Client seam in the NIP-46 core

- Add an additive, transport-neutral **client exchange registration** to `nip46_client.h`, implemented in `nips/nip46/src/core/nip46_session.c`.
  - The registration owns its context after success, with a destroy callback.
  - The exchange takes a serialized signed request, an absolute monotonic deadline, the existing cancellation context, and a synchronous response consumer.
  - The consumer is offered each candidate response event and returns accepted or rejected after the core validates and correlates it. The exchange keeps offering events until one is accepted, the deadline passes, or the request is cancelled.
  - The exchange is synchronous on the calling RPC worker or thread and retains none of its call arguments.
  - Reject replacement on a configured session.
  - No FIPS headers enter the core.
- Select the exchange after the existing rate limit and request envelope preparation, and before relay-specific subscribe, publish and wait. Reuse response validation, decryption, result and error parsing, `_opts` deadlines, async callbacks and pending-request cleanup.
- If the relay persistent and one-shot paths have separate response validators, extract only their common authenticated-response step. Leave their subscription and publish behaviour alone.
- Connection model in the adapter's exchange (matches `fips-signer-kit`):
  - One WebSocket per session, opened on the first RPC after start. On open the adapter sends one `REQ` for kind 24133 with `#p` set to the client pubkey and `since` of now minus 10 seconds.
  - Requests are sent as `["EVENT", ev]`. `OK`, `EOSE` and `NOTICE` frames are skipped.
  - If the connection has closed, the next RPC dials again and re-sends the `REQ`. A request in flight when the socket closes fails with a transport error and is not re-sent on the new connection.
  - Concurrent RPCs on one session share the connection; responses are matched by RPC id.
- Session behaviour with an exchange attached:
  - `nostr_nip46_client_connect()` accepts a `bunker://` link that carries `fips` (with or without relay hints), rejects a broken FIPS link as a whole, and rejects `nostrconnect://` before mutating session state.
  - `nostr_nip46_client_start()` is required before the first RPC. It marks the configured route locally ready, not remotely reachable. `is_running` and the existing state enum report that local lifecycle.
  - Stop rejects new work, closes the connection, cancels and drains registered exchanges, and invalidates late results. Start after stop can reuse the same route and client credentials.
- `connect` accepts only `"ack"` or the echoed secret as success, as the contract requires. W0 confirms the existing core already enforces this.
- The outer encryption on this route is NIP-44 v2 only; the client must not negotiate or fall back to the NIP-04 transport modes on an attached session.
- Existing direct relay calls keep their contracts.
- The initial supported app integration is the C session API. No existing app route picker or GObject API changes. `GNostrNip46Client` does not gain FIPS URI auto-selection.
- An app holding a `GNostrNip46Client` has an attach window: the wrapper creates the core session at construction (`nostr-gobject/src/nostr_nip46_client.c:246`) and only calls `nostr_nip46_client_connect()` inside `gnostr_nip46_client_connect_to_bunker()` (`:268`). Attach through `gnostr_nip46_client_get_session()` between `gnostr_nip46_client_new()` and that call. This depends on the two W0 checks in section 3.6 (core copy binding, and relay-less `bunker://` acceptance); if either fails, the supported integration is raw C sessions only.
- Reuse the NIP-46 client key across restarts. To start using FIPS after pairing over a relay, or after changing the client's mesh node, pair again; changing the client route does not itself move a pin.

### 4.4 Server seam in the NIP-46 core

- Declare an opaque, transport-neutral `NostrNip46ReplySink` in `nip46_envelope.h`, independent of the bunker session. It is a small vtable-backed object:
  - `deliver`: takes ownership of the serialized response event and returns enqueued or refused;
  - `ref` / `unref`;
  - `cancel`;
  - a one-shot accepted-or-failed notification.
  One sink exists per admitted request. In the FIPS adapter, `deliver` wraps the event as `["EVENT", <sub>, ev]` for every matching subscription on connections that have proved the request's author. It reports accepted once the frame is fully written to at least one such connection, either at once or on replay from the held-reply buffer within 120 seconds. It reports failed on expiry, cancel or listener stop.
  The FIPS adapter implements it. `nostr_nip46_bunker_ingest_event` and Signet's private entry point consume it. This is what lets W1 land with no FIPS dependency while W2 compiles against it.
- Add a shared helper (declared in `nip46_envelope.h`, implemented in `nip46_envelope.c`) that parses and verifies a serialized NIP-46 event against an expected recipient and returns an owned validated event with author, event ID, timestamp and content. It uses established event validation, not a second implementation. Signet can use it without constructing a core bunker session.
- Add `nostr_nip46_bunker_ingest_event(session, event_bytes, length, reply_sink)` to `nip46_bunker.h` for request-aware bunkers.
  - It validates the event, decrypts, and enters the same deferred-request construction used by verified relay ingress.
  - Its return distinguishes admitted, rejected and stopped. It neither waits for policy nor reports a signing result.
  - It preserves author, ID and timestamp. `nostr_nip46_bunker_request_relay()` returns `NULL` for stream requests, so Grotto's relay-removal loop (`bunker_service.c:1087-1103`) does not cancel a surviving stream delivery.
- Separate signed reply construction from reply delivery in that core path.
  - A relay request keeps the existing relay publication implementation.
  - A stream request holds a reference to the one-shot sink. Completion hands serialized response ownership to the sink without waiting for socket I/O.
  - Preserve `nostr_nip46_bunker_request_complete_full()` ownership: enqueue success transfers notification data and yields exactly one terminal callback; enqueue failure transfers nothing.
  - Relay acceptance and a completed write to a proved door connection both report `accepted=1` for their own delivery. Hold expiry, cancellation or stop report `0`.
  - Check cancellation before constructing and handing off a reply, while waiting to send or receive, and before reporting acceptance.
  - Never invoke callbacks under a transport lock.
- Concurrency: door connection workers call `nostr_nip46_bunker_ingest_event` concurrently with relay ingress on the same core session. W0 names the state and locks relay ingress touches and decides whether a lock is added. If one is needed, protect the shared request-construction state in the core and release the lock before invoking handlers. The wrapper side already tolerates off-thread invocation: `request_cb` uses atomic queue accounting and a generation check (`nostr-gobject/src/nostr_nip46_bunker.c:112-119`).
- Existing public signatures, relay handlers and standalone direct-cipher callers are unchanged.

### 4.5 Signet integration

- Add a private full-event stream entry point in a new `signet/src/nip46_server_private.h`. It accepts the existing server, the startup bunker identity (Signet has one remote-signer identity per daemon, so one expected recipient), the serialized event, the authenticated mesh peer, the reply sink and the current Unix time. It verifies the complete envelope before constructing the internal request input.
- Keep `signet_nip46_server_handle_event()` as the relay wrapper with its current signature. Route both entry points into one handler with a request-scoped destination, **relay** or **FIPS**. No server-wide "current connection" and no publish override. Every reply call site (`nip46_server.c:459`, `:1171`, and any others found in W0) takes the request destination.
- Keep the current authorization and mutation order: freshness and replay admission, live deny list, pairing or bound-client resolution, method and kind policy, bound custody.
- Keep the same durable replay scopes and the atomic token-consumption and binding transaction. A duplicate arriving on both routes must not execute twice.
- Preserve writer-epoch checks at custody. Do not add an unbound fallback.
- Pairing links: when the FIPS listener is running, the three hand-built `bunker://` strings in `signet/src/key_store.c` (`:625`, `:773`, `:1312`) gain `fips=<node-npub>&fips_port=<port>` alongside their existing `relay=` and `secret=` parameters. The node npub and port come from the startup snapshot. `signetctl provision` output and the NIP-17 handoff carry the same string, so no other surface changes.
- Audit under the existing NIP-46 decision with `route=fips` and `fips_peer_npub` as routing fields, not as the principal. Keep relay publish counters scoped to relays. Record stream delivery failures separately from custody denials.
- Threading: stream ingress runs off the daemon main loop. Serialize Signet's common request decision path across relay and stream ingress with a server-owned mutex, covering replay admission and custody decisions. Hand off the already-built reply outside that mutex. Never wait for relay `OK` or a door write while holding it. Verify the existing relay callback and store lock order before placing the mutex. Relay ingress runs on the daemon main loop, so a stream worker holding the mutex stalls relay handling and management for that time, and nothing inside the decision path may require main-loop iteration or a synchronous invoke, which would deadlock.
- Management and reload keep their existing synchronization. Do not run a stream request against mutable `SignetConfig` storage; stream dispatch uses an immutable startup snapshot.
- `signetd_main.c` owns the node, the listener and that snapshot. Start after the NIP-46 server, replay caches, deny list and existing relay startup are ready. Stop and drain before freeing any of those dependencies.
- Failure policy: explicit enablement plus startup failure exits nonzero through cleanup. After startup, a FIPS outage is diagnostic and the relay and local routes continue. Signet still requires configured NIP-46 relays and keeps its existing management baseline.

### 4.6 Grotto integration

Ownership and lifecycle:

- Only the D-Bus name-owning daemon starts an embedded node. `main_daemon.c` configures the existing `BunkerService` before control starts it.
- Add an owner-context-only, stopped-state configuration setter to `bunker_service.h` for the daemon's immutable FIPS profile.
- `BunkerService` holds one node for the life of the process. No node is created while the bunker's desired state is disabled. The node is created and started lazily, off the owner context, on the first enabled bunker run, and is stopped and destroyed only when the service is freed at process exit. The profile is immutable and restart-only, so the node never needs replacing.
- Each bunker run owns only its **listener**. After `transport_ready()` installs the key and starts the existing relay listener, the run opens its listener on the (already running, or just started) node, and only if the bunker generation is still current. Stopping a run closes its listener and drains its streams; the node stays up. A bunker restart or relay edit therefore drops live streams but not the mesh sessions.
- A single lifecycle worker performs the one-time node start and the final stop. On process exit, join that worker before releasing its configuration.
- `fips_node_start()` has no documented in-progress cancellation. If the service starts closing during the one-time startup, discard the result and destroy the node when the call returns. A run that stops during node startup simply does not get a listener; a later run uses the node once it is up.
- FIPS startup failure is logged as a route failure and must not stop the relay bunker or the local signer. It is not retried within the process.
- **Relay prerequisite at start.** `bunker_service_start()` rejects an empty or invalid relay list, and a failed relay listen sets the ERROR state ("Failed to start bunker listener", `bunker_service.c:669`). Because the FIPS listener opens after the relay listener, a daemon that starts with no usable relay set, or whose relay listen fails, does not serve FIPS. This is intended for this release and is stated in `DAEMON_DEPLOYMENT.md`.

Request path:

- Register ingress against `gnostr_nip46_bunker_get_session()` on the same bunker instance. Door connection workers validate and decrypt through the new core ingress. The existing `request_cb` marshals to the owner context and uses the same queue cap (256) and generation check.
- `request_received()` still uses `signer_caller_for_nip46(client)` and `SIGNER_TRANSPORT_NIP46`. Do not add a `SignerCallerKind`, change `SignerGateContext`, or infer grants from connection state.
- Existing freshness windows, durable `bunker-seen.ini` checks, RPC deduplication, approval and permission revisions, and `--no-approval-ui` apply unchanged.
- An ordinary stream close does not call `signer_gate_connection_closed("nip46:…")`. That would cancel unrelated requests for the same principal.

Pairing acknowledgement:

- Feed the stream outcome through the existing `AckDelivery` / `ack_on_owner()` path. The callback already carries a route-neutral `accepted` flag; renaming `ack_published` to `reply_delivered` is optional and only worth doing if those lines are being edited anyway.
- An undelivered connect response must behave exactly as an unaccepted relay publish does today: the admission stays pending and unconfirmed, with the same lifetime, the same bound on a following RPC waiting in the pairing waiter queue, and the same answer to a retried `connect` from the same client. W0 records that existing behaviour; W4 adds no new semantics and tests the stream route against it.
- Pending consent must persist before any successful connect response leaves the daemon.
- A completed write of the connect response to a connection that proved the client is necessary to confirm a new admission on this route. If no such connection takes it within the 120-second hold, the admission stays unconfirmed. This is weaker evidence than a relay `OK` (section 4.1) and is accepted because it is all the Meshign wire offers.
- Preserve generation, approval-state, cancellation and attempt checks on the owner context.
- Existing paired reconnects and relay-originated success keep their current behaviour.
- A cached response must not confirm an unconfirmed pairing without a delivery callback.

Relay-specific surfaces that stay relay-specific:

- Relay-derived `BunkerState`, relay status rows, and URI/offer creation rules are preserved. Existing relay readiness is still required to create an offer.
- While the FIPS listener is running, bunker offers carry `fips=<node-npub>&fips_port=<port>` in addition to their `relay=` parameters, so the QR code or link Grotto already shows works unchanged in a `fips-signer-kit` app. The offer secret stays single-use, as the contract expects. W0 locates where offers are built; if that is inside `nostr_nip46_bunker_issue_bunker_uri`, the core builder gains optional FIPS fields.
- Grotto accepts only NIP-44 v2 as the outer encryption on this route. Its NIP-04 compatibility modes stay relay-only.
- A running FIPS listener can serve already-paired clients during a relay outage. Transient relay state changes do not stop it.
- Outbound `nostrconnect://` pairing, relay reconfiguration, `get_relays` and `Control1` schemas stay relay-specific.

Stop and name loss:

- Fence stream admission before cancelling gate work and releasing the wrapper and session.
- Wake and drain ingress workers without waiting for the owner context to dispatch pending replies. Late notifications use the existing generation fence.
- If `GrottoControl` has an independent shutdown path that stops or frees the bunker, verify it calls the same service stop. Do not introduce another owner.

### 4.7 Configuration

| Setting | Signet | Grotto daemon |
|---|---|---|
| Enable | `[fips] enabled`, strict boolean, default `false` | `GROTTO_FIPS_ENABLED=1`; absent or `0` disables |
| Listen port | `[fips] port`, integer `1..65535`, default `4846` | `GROTTO_FIPS_PORT`, same contract, default `4846` (Meshign's signer port) |
| Mesh profile | `[fips] node_yaml`, required absolute path; `[fips] state_dir`, optional absolute path | `GROTTO_FIPS_NODE_YAML`, `GROTTO_FIPS_STATE_DIR`, same contract |
| Mesh identity | `SIGNET_FIPS_NSEC_FILE`, required when enabled | `GROTTO_FIPS_NSEC_FILE`, required when enabled |

- Configuration is restart-only for both hosts. Extend Signet's restart-only reload comparison (`config_reload.c`) and keep the running snapshot even when other fields reload. Changes inside a referenced YAML, ACL or key file are not detected on SIGHUP; restart to apply them.
- Keep paths and ports out of snapshots that contain account secrets.
- Mesh YAML: read as a bounded file (256 KiB maximum) and pass it through `fips_node_config_set_yaml()`. Supply the separate required key through `fips_node_config_set_secret_key()`, which overrides any YAML identity. Document that the YAML must not carry secrets. Never log its contents or raw parsing diagnostics.
- Mesh key file contract, identical for both hosts: no symlinks, a regular file owned by the effective UID, no group or world permission bits, at most 4 KiB, one line containing an `nsec` or 64 hex characters, optional final LF or CRLF. Validate that the key is usable, wipe temporary key material, and never silently generate a replacement.
  - Signet reuses its protected secret reader (`signet_secret_input_file`, `secret_input.h:8`) and decode rules.
  - Grotto applies the same contract in the daemon profile loader. The baseline also says Grotto applies its profile guard before profile reads in tests; that guard was not located by name during verification, so W4 must find it or drop the requirement with a note in its bead.
- Clients bring a host-managed node and identity. The adapter does not start a second node or persist a client key.
- First documented deployment recipe, based on `exchange.c`: explicit UDP transport and static `peers`. For a container, the UDP binding and exposure are separate from the mesh stream port. Desktop deployments also need an explicit reachable mesh path. Configured FIPS rendezvous can be used, but the signing adapter does not add peers from pairing links, enable open discovery, or configure public relays.
- Log the node npub (8-character prefix only) and port only after listening starts, and distinguish "listener started" from "a remote peer can reach it".
- Pass library diagnostics through a short host log callback that never calls back into `libfipsnode`.

### 4.8 Transport bounds and failure behaviour

The door's limits follow Meshign's, which were tuned against real abuse runs, adjusted where nostrc has more information (the mesh peer identity) or a different approval model.

Connection admission:

- One accept worker and at most **32 connections** per listener, at most **4 per authenticated mesh peer**. Refuse excess before any allocation.
- **Prove deadline.** A connection that has not, within **10 seconds**, sent a verified request authored by a paired client is closed. One exception, which Meshign does not need because its `connect` pairs at once: a connection whose `connect` request is waiting for a Grotto approval, or for a Signet pairing decision, is kept while that request is pending. An accepted write of the pending pairing reply gives the receiving connection and any still-attached source a fresh **10 seconds** for a paired request. At most **2** such pending-pairing connections exist per listener; further ones are closed. This is the earlier unpaired cap in connection form, and it stops approval-pending connections from crowding out paired clients.
- A new connection cannot be evicted for its first **3 seconds**. When the listener is full, the oldest unproven connection past that grace is closed to admit a newcomer; if every connection is proven or new, the newcomer is refused.
- **4 reserved slots** beyond the 32 allow paired clients to reconnect through a flood of fresh connections. A reserved connection has **2 seconds from accept**, including HTTP upgrade and any deferred decision, for its first event to establish paired status.
- The listener-wide pre-verification budget is **32 burst / 16 events per second**, split into **24/12** for paired-classified connections and **8/4** for unproven connections. Each unproven connection is also capped at **4/2** and closes after its third bad signature. Over the limit: `OK false`, `rate-limited: too many requests in flight`.
- Deployment docs recommend FIPS peer ACLs where the set of client nodes is known.

Per-connection limits:

- At most **20 subscriptions** and **8 requests in flight**.
- Inbound message cap **131,072 bytes**; larger gets `NOTICE "invalid: message too large"`. Outbound frames never exceed **131,072 bytes**.
- The HTTP upgrade request is capped at 8 KiB and must complete within 5 seconds.
- Fragmented messages are reassembled only up to the inbound cap. Reject reserved bits, unmasked client frames, and control frames over 125 bytes, per RFC 6455.

Listener-wide limits:

- Held replies: at most **64**, each for at most **120 seconds**, replayed only to a connection that proves the client.
- A recent-request-id set rejects duplicates with `OK false`, `duplicate: already taken`. It is sized to the skew window and is not the replay defence (section 4.2).
- Receive buffers are bounded by connections times the inbound cap; held reply payloads are bounded by the held-reply quota times the outbound cap. JSON parsing and downstream work have their own allocation overhead within these input and request bounds.
- Existing per-principal gate and replay limits still apply. Rate-limit connection-level diagnostics.

I/O rules:

- Nonblocking stream I/O with readiness waits and a cancellation wake-up. No `SO_RCVTIMEO`.
- `MSG_NOSIGNAL` on Linux; the library-provided `SO_NOSIGPIPE` on macOS.
- The accept worker waits on `fips_listener_fd()` plus a shutdown wake-up. As the single accept caller, it gives `fips_stream_accept()` a finite **50 ms** bound after readiness. Remove waits and join that caller before closing the listener.
- Only a connection's own worker closes its fd. Stop wakes it rather than closing a descriptor another thread may still use.
- A connection that is quiet but proven stays open; the door answers pings and sends its own ping after 60 seconds of silence, closing after a further 30 seconds without a pong.

Request lifetime:

- After admission the host has up to **300 seconds** for policy and response production. Clients wait 120 seconds for `connect` and 60 seconds otherwise, so a later answer is held for a reconnecting client for up to 120 seconds and then dropped.
- A closed connection detaches its deliveries, not its principal. An already-admitted gate or custody operation can finish under existing policy bounds; its reply goes to another connection that proves the client, or is held, or is dropped. Listener stop does not wait for a Grotto approval callback.

Client behaviour:

- The existing absolute RPC deadline covers the rate gate, dial, handshake and wait. Defaults for an attached session follow the contract: 120 seconds for `connect`, 60 seconds for later calls.
- A single dial is bounded to the lesser of the remaining time and **2 seconds**. `fips_stream_connect()` has no per-call cancel handle, so check cancellation before and after the dial and close any fd returned for a cancelled request. After the dial, I/O wakes on cancellation.
- Before sending, a request whose plaintext exceeds 65,535 bytes or whose frame exceeds 65,536 bytes fails locally without touching the network.
- Error mapping:

| Condition | Client error |
|---|---|
| No route, refused, node stopped, handshake failure, socket closed, write failure, short dial timeout before the RPC deadline | transport error (`NOSTR_NIP46_RPC_ERR_TRANSPORT`) |
| Overall deadline expiry | timeout |
| Request too large to send | protocol error (`NOSTR_NIP46_RPC_ERR_PROTOCOL`), rejected before the network is touched. Corrected during W2: the core has no invalid-argument class and none is added. |
| Inbound frame over 131,072 bytes | connection closed, transport error |
| Remote method error, or a `connect` answer that is neither `ack` nor the secret | existing remote-error classification |
| Async cancellation | existing `"cancelled"` behaviour |

- Responses that fail any check, including decryption, are skipped, not errors; the call ends by deadline if no valid response arrives. (Corrected during W2: an earlier row mapped a failed decryption to a decrypt error, which contradicted section 4.1 and could fail an unrelated call on a shared connection.)
- No automatic retry of a request, no relay fallback.

Shutdown order: admission fence → close connections, wake and drain their workers → fail held and outstanding deliveries → close listener → stop and destroy the owned node. Daemons use immediate node stop once deliveries are either written or failed. A caller-supplied client node is never stopped by the adapter.

Node events: use `fips_node_event_fd` only if the host monitors runtime state. One owner drains to `EAGAIN` and rereads status after overflow. No timer-based mesh discovery or relay polling is added.

### 4.9 Build and platform contract

- Add top-level CMake option `BUILD_NIP46_FIPS=OFF`. Enabling it requires `BUILD_FIPS`, the NIP-46 core, and Linux or macOS. An unsupported request fails at configure time.
- Register the adapter after its prerequisites and attach it to `signetd` and to the Grotto daemon and bunker targets, not to the GUI entry point.
- No mandatory FIPS dependency is added to the NIP-46 core or `nostr-gobject`. Builds without the option keep their existing link graphs.
- Runtime enablement in a build without the option: Signet rejects it at startup; Grotto logs that the route is unavailable and keeps its local and relay services.
- Signet standalone Meson: add `signet_enable_fips` (boolean, default `false`) to `signet/meson_options.txt`. When true:
  - compile the same adapter sources (`nips/nip46/src/fips/`) into the daemon build;
  - require shared `libfipsnode >= 0.2.0` through pkg-config from a CMake install;
  - require the matching prebuilt nostrc NIP-46 core (under `nostrc_build_dir`) that contains the new exchange and ingress symbols;
  - the adapter and core headers include the CMake-generated `nostr/nip46/export.h`; the existing per-NIP `export_inc` path under `nostrc_build_dir` (`signet/meson.build:251-252`) must cover the adapter's compile, and the adapter's own symbols need no export macro when compiled into the daemon;
  - do not invoke CMake from Meson, and do not add a static FIPS archive to the hand-maintained link list.
- ABI: on the enabled route check that both the header ABI (`FIPS_NODE_ABI_VERSION`) and the runtime ABI (`fips_node_abi_version()`) are at least 6. A matching package version alone is not the runtime check.
- The shipped Signet image stays default-off: its CMake configure (`signet/Dockerfile:21`) does not set `BUILD_NIP46_FIPS`. The existing Linux/amd64 deployment baseline is unchanged.
- Verify POSIX adapter behaviour on Linux and macOS. Windows stays disabled for the adapter even though `libfipsnode` builds there.
- `fipsd/include/fips/node.h` and `fipsd/cmake/FipsNode.cmake` are not modified.

## 5. File-by-file impact

| File | Change |
|---|---|
| `nips/nip46/include/nostr/nip46/nip46_client.h`, `nips/nip46/src/core/nip46_session.c` | Optional client exchange registration with ownership docs. Integrate above the relay-specific exchange; share response validation; preserve result, error and cancellation behaviour. |
| `nips/nip46/include/nostr/nip46/nip46_bunker.h`, `nips/nip46/src/core/nip46_session.c` | `nostr_nip46_bunker_ingest_event` and the reply-sink contract. Share request construction and response creation; separate delivery without changing relay APIs. |
| `nips/nip46/include/nostr/nip46/nip46_envelope.h`, `nips/nip46/src/core/nip46_envelope.c` | Reusable verified-event entry point with required recipient validation, built on existing codecs and verification. |
| `nips/nip46/include/nostr/nip46/nip46_uri.h`, `nips/nip46/src/core/nip46_uri.c` | `NostrNip46BunkerURI` gains `fips_node_npub`, `fips_port` and the validated `fips_addr` list; the parser applies the link rules in section 4.1 (valid, broken, not-FIPS); a builder emits the `fips` keys. Additive; existing relay-only links parse as before. |
| **New** `nips/nip46/include/nostr/nip46/nip46_fips.h`, `nips/nip46/src/fips/` (door server, door client, WebSocket codec) | The optional adapter and its documented host ownership contract. Depends on the core seams, not on daemon code. |
| **New** `nips/nip46/tests/vectors/fips-links.json` | Link vectors taken from `fips-signer-kit` `vectors/links.json` (MIT, with attribution and the source commit), so nostrc's parser is held to the same cases. |
| `signet/src/key_store.c` | The three hand-built bunker URIs gain the FIPS parameters when the listener is running. |
| Root `CMakeLists.txt`, `nips/nip46/CMakeLists.txt`, `nips/nip46/TestInventory.cmake` | Declare and order `BUILD_NIP46_FIPS` and the `nostr_nip46_fips` target; export additive core symbols; register tests. |
| **New** `nips/nip46/tests/test_nip46_fips.c`, `test_nip46_fips_ws.c`, `test_nip46_fips_links.c`, and a fuzz target for the WebSocket and door parsers | WebSocket codec, door message handling, proof rule and held replies, link vectors, deadlines and cancellation, terminal sink behaviour, and the reusable client against a real embedded listener in a separate process. |
| `signet/src/nip46_server.c`, **new** `signet/src/nip46_server_private.h` | Single shared request path with per-request reply destination and stream provenance. Public `signet/include/signet/nip46_server.h` is unchanged. |
| `signet/include/signet/signet_config.h`, `signet/src/signet_config.c`, `signet/src/config_reload.c` | `[fips]` fields and defaults, strict validation, restart-only comparison, safe diagnostics. The mesh secret is loaded at daemon startup with the protected reader. |
| `signet/src/signetd_main.c` | Node, listener and snapshot ownership; startup and cleanup ordering. |
| `signet/CMakeLists.txt`, `signet/meson.build`, `signet/meson_options.txt` | Optional dependency wiring. No FIPS dependency for `signetctl` or the Git credential helper. |
| `signet/tests/CMakeLists.txt`, `signet/tests/meson.build`, **new** `signet/tests/test_nip46_fips.c` | Register the same opted-in daemon and custody tests in both builds; keep `signet/tests/check_test_parity.sh` expectations in step. |
| `apps/grotto/daemon/main_daemon.c` | Read the daemon FIPS profile from the environment and configure `BunkerService` before control starts it. |
| `apps/grotto/src/bunker_service.h`, `apps/grotto/src/bunker_service.c` | Owner-only configuration setter; process-lifetime node with a generation-scoped listener per run; stream completion through the existing pairing callback. |
| `apps/grotto/CMakeLists.txt` | Link the adapter into the daemon and `grotto_bunker_core` when the option is on. |
| `apps/grotto/tests/test-bunker-e2e.c` and its registration in `apps/grotto/tests/CMakeLists.txt` | Real daemon ownership, pairing persistence and delivery confirmation, cross-route behaviour, using the existing private relay fixture. |
| `signet/signet.conf.example`, `signet/README.md`, `apps/grotto/DAEMON_DEPLOYMENT.md` | Startup, endpoint provisioning, credential, reachability and failure contracts. |
| `VERSION_MANIFEST.md` and the version sources it names | Updated in the same commit as each component's additive change. No change to published tag metadata. |

Not changed: the `nostr-gobject` wrapper sources and headers, `signer_caller.h`, `signer_gate.h`, NIP-5F, NIP-5L, `fipsd/`. Their current interfaces already serve the intended roles once full-event ingress and per-request delivery exist. One caveat: the shared `nostr_gobject` library embeds the NIP-46 core, so its binary gains the new core symbols when rebuilt. If W0 finds that new core symbols must be reached through that library's copy, `nostr-gobject/CMakeLists.txt` gains an export step and the component gets its own SemVer row.

## 6. Work items

Beads (epic `nostrc-r61m6`): W0 `nostrc-c48xz`, W1 `nostrc-01vhn`, W2 `nostrc-p28tu`, W3 `nostrc-zxby2`, W4 `nostrc-iu3u8`, W5 `nostrc-866zs`, W6 `nostrc-bjeh5`. Claim the item's bead before starting it (`bd update <id> --claim`). Progress and verification are recorded in the beads, not here.

| ID | Goal | Done when | Key files | Depends on | Size |
|---|---|---|---|---|---|
| W0 | Confirm the extraction points in section 3.6 and the lock order. | A bead note names the functions and lines for: core signature and recipient validation, client persistent and one-shot response paths, core bunker deferred-request and reply construction, every Signet reply call site, and the Signet relay-callback/store lock order. It also confirms that no relay-acceptance callback carries an undisclosed authority mutation, and answers every other bullet in section 3.6: core session concurrency decision, which core copy owns wrapper-created sessions, no main-loop dependency inside Signet's decision path, relay-less `bunker://` through the GObject client, and Grotto's existing unaccepted-connect behaviour. Repository hooks installed (`scripts/install-hooks.sh`). | `nips/nip46/src/core/nip46_session.c`, `signet/src/nip46_server.c`, `signet/src/relay_pool.c`, `nostr-gobject/CMakeLists.txt`, `nostr-gobject/src/nostr_nip46_client.c`, `apps/grotto/src/bunker_service.c` | none | M |
| W1 | Land the transport-neutral core seams and the link grammar, with no FIPS dependency. | The `bunker://` parser and builder handle the `fips` keys and pass the imported link vectors. `NostrNip46ReplySink`, verified-event helper, `nostr_nip46_bunker_ingest_event`, per-request reply delivery and client exchange registration exist. Existing relay connect, signing, rejection, cancellation and `OK` behaviour pass at their real entry points. Relay policy is unchanged. NIP-46 version updated. | `nip46_client.h`, `nip46_bunker.h`, `nip46_envelope.h`, `nip46_uri.h`, `nip46_session.c`, `nip46_envelope.c`, `nip46_uri.c`, `VERSION_MANIFEST.md` | W0 | L |
| W2 | Add the optional adapter and its deterministic transport tests. | `BUILD_NIP46_FIPS=ON` builds `nostr_nip46_fips` on Linux and macOS; the two-process tests in section 8.2 pass; the default-off build links without FIPS. | `nip46_fips.h`, `nips/nip46/src/fips/`, the three test files and fuzz target, root and `nips/nip46` CMake | W1 | XL |
| W3 | Wire Signet, with config, both builds, tests and version in one change. | The checks in section 8.3 pass against a real `signetd` with persistent custody, in CMake and Meson, enabled and disabled. Docs and example config updated. | `signet/src/nip46_server.c`, `nip46_server_private.h`, `signet_config.*`, `config_reload.c`, `signetd_main.c`, both build files, `signet/tests/*` | W2 | L |
| W4 | Wire the Grotto daemon, with profile loading, service lifecycle, tests and version in one change. | The checks in section 8.4 pass with the daemon on a private bus. Deployment doc updated, including the relay prerequisite. The profile-guard requirement (section 4.7) is located or dropped with a note. | `main_daemon.c`, `bunker_service.[ch]`, `apps/grotto/CMakeLists.txt`, `test-bunker-e2e.c` | W2 | L |
| W5 | Gate and protocol review before merge. | `scripts/test-gate.sh` run for changed code and downstream consumers, with its selections inspected for the new build paths. `nostr-protocol-smells` (or the `nostr-protocol-review` workflow) run with focus on unchanged relay semantics and the cross-route delivery and replay boundary. Actual runs and any unavailable platform or deployment checks recorded in the beads. | — | W3, W4 | S |

| W6 | Prove interoperability with the reference implementations. | The manual checks in section 8.6 are run and their results recorded: a `fips-signer-kit` client pairs and signs with Grotto, and the nostrc client pairs and signs with Meshign. Needs a device with FIPS Node and Meshign (TestFlight) and a reachable mesh path; owner-run acceptance, tracked as its own bead per `AGENTS.md`. | — | W4 (and W2 for the client direction) | M |

W3 and W4 are independent of each other and can be delivered in parallel by separate owners after W2. The mesh-level compatibility check in W0 (in-tree `fipsd` against the `btcforplebs` fork) gates W6 and should be attempted early, because a failure there changes what "interoperate" can mean.

## 7. Risks, migration and versioning

### Risks

- **Delivery and thread ordering are the main implementation risks.**
  - Signet: every reply path must take the request destination, and nothing may hold the new serialization mutex while waiting on publication.
  - Grotto: an undelivered or late-delivered connect response must be handled against a stopped or superseded bunker, including a subsequent RPC arriving before confirmation.
- **Core refactor regressions.** Separating reply construction from delivery touches the relay path every NIP-46 consumer uses. W1 lands with relay regression tests for that reason.
- **The interop target is a moving beta.** Meshign and `fips-signer-kit` describe themselves as experimental and still changing, and the contract has already changed once (`fips_addr` on port 80 became `fips` plus `fips_port`). The plan pins the commits it was read from (section 4.1) and imports the link vectors; a later contract change means revisiting section 4.1.
- **Mesh-level compatibility is unproven.** Grotto would run nostrc's C `fipsd` and Meshign's phone runs FIPS Node, built on the `btcforplebs/fips` fork: two different FIPS implementations. Matching the signer wire is not enough if they cannot form a session. W0 checks this before the rest is built on it.
- **A hand-written WebSocket codec is attack surface** reachable by any mesh peer before authentication. It is kept small, bounded, unit-tested and fuzzed.
- **Delivery evidence is weaker than on relays.** New-pairing confirmation in Grotto rests on a completed socket write (section 4.6).
- **Unstable upstream.** FIPS protocol and `libfipsnode` (0.2.0, Unreleased, ABI 6) may change. The adapter checks header and runtime ABI and is off by default.
- **Two copies of the NIP-46 core.** The shared `nostr_gobject` library and `grotto_bunker_core` both carry the static core (section 3.5). If file-static state differs between copies, calls on a wrapper-created session from the other copy can misbehave, most plausibly under macOS two-level namespaces. W0 settles the binding rule before W1 fixes the API shape.
- **Main-loop stall in Signet.** The shared decision mutex means a slow custody operation on a connection worker delays relay handling. Covered by the concurrency checks in section 8.3.
- **One node per process.** A client app that later embeds FIPS for another purpose must share its node with the adapter; the adapter borrows a node and never creates one.
- **Reachability is an operator concern.** A started listener does not mean a peer can reach it; the logs and docs say so.

### Migration and rollback

- **No stored-data migration.** Signet bindings and fences, and Grotto grants, transport custody and replay data keep their schemas.
- The mesh identity file is an operator-provisioned credential, not a migrated signer key. Preserve it across upgrades. Rotating it changes the advertised endpoint and requires client reconfiguration, not re-pairing.
- **Rollback removes the route, not its effects.** Disable FIPS and restart before rolling back the binary. Authorization state created through ordinary NIP-46 pairing over FIPS remains valid on the relay route. In-flight custody or consent may have executed even if the reply was lost; do not resend automatically.

### Versioning (`VERSION_MANIFEST.md`)

| Component | Class | Declared now | Proposed | Sources to update |
|---|---|---|---|---|
| NIP-46 client/provider | MINOR (additive public API and URI fields; optional adapter ships as part of this component) | 0.2.2, Unreleased | 0.3.0 | `nips/nip46/CMakeLists.txt` (`declare_component_version`) |
| signet | MINOR (new config section, optional transport, pairing links gain FIPS parameters when enabled) | 0.10.0 (latest release `0.10.0-rc.6`) | 0.11.0 | `signet/meson.build`, `SIGNET_VERSION`, `SIGNETCTL_VERSION`, `signet/CMakeLists.txt` |
| Grotto | MINOR (new daemon environment contract, optional transport, offers gain FIPS parameters when enabled) | 0.1.3, unreleased beyond `0.1.1-alpha1` | 0.2.0 | `apps/grotto/CMakeLists.txt`, `apps/grotto/meson.build` |
| libfipsnode, fipsd, nip55l, nip5f | No bump | — | — | Record the decision in the bead. |
| nostr-gobject | No bump expected; decided in W0 | 3.1.1, Unreleased | — | No source or header change is planned. If W0 requires exporting the new core symbols from the shared library, treat that as an additive change and add a row (`nostr-gobject/CMakeLists.txt`, `nostr-gobject/meson.build`). |

The manifest has precedent for folding MINOR-class additions into a still-unreleased declared version at the owner's direction. Whether to bump or fold for each of the three components is open question 2; the default is the "Proposed" column.

## 8. Verification

### 8.1 Test environment rules

- Two embedded nodes run in **separate child processes** (one node per process), with explicit test keys, static peers, loopback UDP only, and private temporary state directories.
- No TUN, public relays, DNS discovery or Internet access.
- Synchronize with readiness pipes and node events or status, as `fipsd/examples/fipsnode/exchange.c` does. No sleeps.
- On macOS follow `AGENTS.md`: `-DNIP55L_SECRET_BACKEND=libsecret`, a throwaway Secret Service on a private bus, and `tests/common/nostrc-test-keychain-guard.h`. Never touch the login keychain.
- Never use `relay.damus.io` in fixtures, defaults or docs.

### 8.2 Core and adapter (W1, W2)

- Relay regressions at real entry points: connect, signing, rejection, cancellation, `OK` handling.
- Link grammar: every case in the imported `fips-links.json` vectors (valid, broken, not-FIPS), plus a round trip through the builder.
- WebSocket codec: handshake success and each malformed-handshake rejection; masked and unmasked frames in each role; fragmentation; ping/pong; close; partial reads and writes; inbound boundary at exactly 512 KiB and one byte over; outbound never above 131,072 bytes; the fuzz target runs clean.
- Door messages: each row of the table in section 4.1, including the exact `OK false` reason strings, immediate `EOSE`, `AUTH` tolerated, and the same `OK true` for an event addressed to a foreign `p` tag.
- Proof rule: a connection with only a `REQ` receives nothing; a response reaches only connections that sent a verified event from that client; a held response is replayed to a reconnecting proved client within 120 seconds and dropped after; the 65th held reply evicts the oldest.
- Envelope: wrong kind; bad signature; recomputed ID mismatch; stale and future `created_at`; duplicate id; NIP-04 payload dropped unread.
- Client: response from the wrong author; wrong recipient; wrong RPC ID; wrong subscription; oversized request refused before sending; `connect` answered with something other than `ack` or the secret; each row of the error-mapping table in section 4.8; reconnect after socket close re-sends `REQ` and does not re-send the lost request.
- Sink: `accepted=1` only after a completed write to a proved connection; `accepted=0` on hold expiry, cancel and stop.
- Cancellation during dial and during response wait; stop with a live connection; a retained sink completed after listener stop is terminal and harmless.
- Admission limits: 33rd connection handling (evict oldest unproven past grace, else refuse); reserved slot kept only by a paired client; fifth connection from one peer refused; unproven connection closed at 10 seconds; third pending-pairing connection closed; token bucket exhaustion; accepted stream with an empty peer npub rejected.
- A golden transcript test replays the message sequence a `fips-signer-kit` client sends (taken from `CONTRACT.md` section 3) against the door and checks the replies byte for byte where the contract fixes them.
- `NostrNip46ReplySink`: `deliver` after `cancel` is refused; exactly one terminal notification in every path.
- Default-off build links with no FIPS symbols.

### 8.3 Signet (W3)

Against a real `signetd` with persistent custody:

- Pair through FIPS, then reuse the binding on the same FIPS mesh node and over the relay. A different FIPS node gets no proof or reply until an authorized new pairing moves the pin.
- A fenced identity signs through FIPS for its valid writer and is refused for an invalid writer or a revoked binding.
- The same signed event submitted on both routes executes custody once.
- Losing the connection after commit does not roll back the consumed token or the binding, and the reply is replayed if the client reconnects and proves itself within the hold.
- Audit records carry `route=fips` and `fips_peer_npub`, with the NIP-46 client as principal.
- Enabled-but-broken configuration (bad port, missing YAML, bad key file permissions, symlinked key file) exits nonzero. A build without the option rejects `[fips] enabled=true`.
- SIGHUP with a changed `[fips]` value warns restart-only and keeps the running snapshot.
- A stream request concurrent with a relay request, and concurrent with SIGHUP, completes without deadlock.
- A revoked or unbound client's request on a FIPS connection receives Signet's normal encrypted error reply, and that connection is still closed at the prove deadline. (Replaces an earlier pending-pairing check: Signet decides pairing synchronously, so it never has a pending-pairing connection.)
- `signetctl provision` returns a link with `fips` and `fips_port` when the listener is running and without them when it is not.
- Shutdown with a live stream and with a request in flight drains cleanly.
- CMake and Meson, each enabled and disabled; `signet/tests/check_test_parity.sh` passes.

### 8.4 Grotto (W4)

With `grotto-daemon` on a private bus, the private relay fixture and a temporary profile:

- A bunker offer shown by Grotto carries `fips` and `fips_port` and parses as valid under the imported link vectors' rules.
- That offer submitted over FIPS pairs: pending consent is durable before the reply leaves, and admission is confirmed only after the response is written to a connection that proved the client.
- With the client gone before the response is written, the pairing stays unconfirmed after the 120-second hold; a cached response does not confirm it.
- An approval that takes longer than 10 seconds does not get its connection closed by the prove deadline.
- Subsequent signing passes through the signer gate as `SIGNER_TRANSPORT_NIP46`.
- The same event on both routes is rejected as a replay on the second.
- Removing a relay does not cancel a live stream request.
- With the pending-pairing cap reached by approval-pending `connect` requests, a paired client still signs over FIPS.
- A retried `connect` after an undelivered response behaves as the relay route does after an unaccepted publish (behaviour recorded in W0).
- Bunker restart and relay reconfiguration close the listener and reopen it on the same node; the node is created once per process.
- Relay listen failure at start: FIPS is not served and the state is ERROR, as documented.
- Name loss, stop during node startup, and stop during a pending approval all complete without leaks or late confirmations (Groundhog/ASan rules in `AGENTS.md` apply; no new `lsan.supp` entries).
- FIPS startup failure leaves the relay bunker and the D-Bus signer running.
- With the option off or `GROTTO_FIPS_ENABLED` unset, no node is created.

### 8.5 Commands

- `scripts/test-gate.sh` (affected selection), and `scripts/test-gate.sh --base "$BASE" --head "$HEAD_SHA" --explain` to confirm the new paths select the NIP-46, Signet and Grotto suites.
- `ctest -R '^Fips'` only if `fipsd/` is touched, which this plan does not intend.
- `nostr-protocol-smells` before merge.

### 8.6 Interoperability with Meshign and `fips-signer-kit` (W6, manual)

These need real devices and a reachable mesh path, so they are owner-run acceptance, not part of the automated gate. Use throwaway keys, as Meshign's own site advises.

- **Kit client to Grotto.** An app built on `fips-signer-kit` (its sample app will do), on a phone running FIPS Node, scans a Grotto offer, completes `connect`, then `get_public_key`, `sign_event`, `nip44_encrypt` and `nip44_decrypt`. A request needing approval in Grotto completes after the tap. A kind 3 event near the size ceiling (about 500 follows) signs; one over it fails on the client with its too-large error.
- **nostrc client to Meshign.** A nostrc C client with an embedded node pairs with a Meshign link and runs the same five calls, including one held for a tap on the phone, and one issued while the phone is locked.
- **Reconnect.** In both directions, dropping the mesh path mid-request and restoring it within two minutes still delivers the answer.
- Record FIPS Node, Meshign and kit versions with the results. If the mesh-level session cannot be formed at all, record that as the blocker and stop.

## 9. Open questions

1. **Grotto configuration surface.** This plan uses daemon environment variables only, with no settings UI, GSettings key or `bunker.ini` field. Grotto's other bunker state lives in `bunker.ini` and the settings page. Is environment-only acceptable for the first release, or should the route be visible and switchable in the app?
2. **Bump or fold.** NIP-46 (0.2.2), Signet (0.10.0, at rc.6) and Grotto (0.1.3) all have unreleased declared versions. Should the MINOR additions bump to 0.3.0 / 0.11.0 / 0.2.0 or fold into the unreleased versions?
3. **Signet container.** The launch image is default-off. Is a FIPS-enabled image profile wanted (as with the `passkeys` image), or is this route for non-container deployments only for now?
4. **First client consumer.** The reusable client is a C session-level API with no app wired to it. Which app should adopt it first (gnostr, Groundhog, an agent SDK)? That adoption is separate work and would decide whether a GObject convenience is worth adding later.

5. **Signet's wire.** You asked for Grotto to match Meshign. Because one adapter serves Grotto, Signet and the client, this plan gives all three the same wire. Say so if Signet should keep a different format; that would mean a second server implementation.
6. **Relay-free Grotto.** Meshign runs with no relays at all. Grotto in this plan still needs a working relay set before its FIPS listener opens (section 4.6). Is a FIPS-only bunker wanted?

## 10. Changes from the planning baseline

The `context_builder` export was the baseline. These points were corrected or resolved against the code; nothing else was dropped.

- "Locate" placeholders resolved: core implementation is `nips/nip46/src/core/nip46_session.c` and `nip46_envelope.c`; tests are in `nips/nip46/tests/` with `TestInventory.cmake`; Signet's Meson options are in `signet/meson_options.txt`; Signet reply call sites are `nip46_server.c:459` and `:1171`.
- Added from verification: Grotto's Meson build has no daemon target, so the route is CMake-only there while its version source still needs updating; the shipped Signet image builds `signetd` with CMake and stays default-off.
- The scaffold's working idea of putting `fips://` in the `bunker://` `relay=` parameter was overturned by the baseline and is recorded as a rejected alternative in section 2.
- The baseline's "Grotto applies its profile guard before profile reads in tests" could not be matched to a symbol; it is kept as a requirement to locate in W4 (section 4.7).
- Version numbers confirmed against `VERSION_MANIFEST.md`; the fold-versus-bump precedent is surfaced as open question 2.
- **Replaced after design review:** the baseline had `BunkerService` own a node per bunker run with a serial worker guarding replacement. This plan keeps one node per daemon process and a listener per run (section 4.6). It meets the same requirements (no node while disabled, daemon-only ownership, clean stop) with less lifecycle handling, because the code restarts runs on every start and relay edit.
- **Replaced on user direction (2026-12-18, Meshign interoperability):** the baseline's nostrc-only stream profile (`NIP46-FIPS/1` line, one RPC per stream, JSON `ack` receipt, 1 MiB lines, 8 workers) and its separate `fips://` endpoint are gone. Sections 4.1, 4.2, 4.3 and 4.8 now specify the Meshign door wire and the `fips=` link form, and `nip46_uri.h` moves from "not changed" to changed. The client receipt-ordering rule and the per-stream unpaired cap were re-expressed for long-lived connections (hold-and-replay; pending-pairing connection cap). The core seams, Signet custody design, Grotto ownership model, configuration contract and build contract carry over unchanged.
- **Demoted after design review:** the `ack_published` → `reply_delivered` rename is optional.
- **Added after design review** (absent from the baseline): the core-declared `NostrNip46ReplySink`; a cap on unpaired requests and a client receipt-ordering rule (both since re-expressed for the Meshign wire, see above); the Grotto relay prerequisite at start; the Signet main-loop rule for the decision mutex; the duplicate-core and GObject attach-window checks in W0; the Meson generated-header dependency. Review: `docs/reviews/fips-signing-route-2026-12-18-focused-critique.md`.

## 11. References

- `fipsd/include/fips/node.h`, `fipsd/cmake/FipsNode.cmake`, `fipsd/examples/fipsnode/exchange.c`, `fipsd/README.md`
- `docs/designs/fips-embedded-ipv6-spike-2026-12-11.md`, `docs/plans/fips-open-issues-2026-12-11.md`
- `nips/nip46/include/nostr/nip46/` (`nip46_client.h`, `nip46_bunker.h`, `nip46_envelope.h`, `nip46_uri.h`)
- `signet/README.md`, `signet/INTEGRATION.md`, `signet/docs/THREAT_MODEL.md`, `signet/docs/WRITER_EPOCH_CUTOVER.md`
- `apps/grotto/DAEMON_DEPLOYMENT.md`, `apps/grotto/README.md`
- `VERSION_MANIFEST.md`, `AGENTS.md`, `docs/TESTING.md`
- Upstream FIPS (`jmcorgan/fips`, Rust): sibling workspace root `fips`. Compatibility reference only, not a dependency.
- Meshign: <https://meshign.app>, <https://github.com/btcforplebs/meshign> (read at `7953c5c`)
- `fips-signer-kit`: <https://github.com/btcforplebs/fips-signer-kit> (read at `38ce7be`), especially `docs/CONTRACT.md` and `vectors/links.json`
- FIPS Node app and fork: <https://github.com/btcforplebs/fips-apple>, <https://github.com/btcforplebs/fips>
