# FIPS signing in nostrc client apps and Metadesk: Plan

Status: plan only, 2026-12-19. No code was written and no builds or tests were run for this document. Task tracking for execution belongs in beads (`bd`), not in this file. Metadesk work is tracked in Metadesk's own beads (`md-` prefix).

Baseline: branch `feat/fips-signing-route` at `cc374a7dc` (not on `master`, not pushed), which holds the signer side built from `docs/plans/fips-signing-route-2026-12-18.md`. Metadesk was read at `d84a6c7`.

## 1. Summary

The signer side exists: Signet and `grotto-daemon` serve NIP-46 over FIPS, and `nostr_nip46_fips` already contains a client that attaches to a core `NostrNip46Session`. No app uses that client yet. This plan wires it into the apps that hold their own NIP-46 session: Gnostr, Groundhog, nostr-homed and Metadesk.

Apps that sign through a local Grotto over D-Bus (`org.nostr.Signer`) need no change. They are not NIP-46 clients.

The work is three shared pieces and four app integrations:

1. **Adapter additions** (`nips/nip46`): a pkg-config file, and a standalone form of the client exchange for hosts that do not use the core session (Groundhog).
2. **A shared node owner** (`fipsd`): a small plain-C helper that owns the one embedded node a process may have, persists its key, and brings a signer's node into reach before the first request.
3. **One route rule** used by every app: a pairing link that carries a FIPS address is used over FIPS, with no silent switch to relays.
4. **App integrations**: Gnostr first (smallest, uses the core session directly), then Groundhog, nostr-homed (conditional) and Metadesk (separate repository).

Everything stays opt-in at build time and default off.

## 2. Decisions

### Carried over from the signer-side plan

| Topic | Decision |
|---|---|
| FIPS surface | Embedded `libfipsnode` in-process. Not a system `fipsd`, not the TUN. |
| Wire | The Meshign / `fips-signer-kit` door wire. Clients built here can therefore also pair with Meshign and Amber's mesh bunker, subject to the untested mesh-level compatibility noted in section 7. |
| Identity | The node key is a network identity only. The NIP-46 client key still authorises. |
| Route pinning | A signer ties a FIPS pairing to the mesh node that paired (`nostrc-314qm`). |

### Confirmed by the user (2026-12-19)

| Topic | Decision |
|---|---|
| Node per app, helper in `fipsd/`, no automatic relay fallback | Confirmed as recommended below. |
| Metadesk pairing | The manager asks the running host (or client) process to pair. |
| nostr-homed | In scope, still subject to the process check in C0. |
| Flatpak | Gnostr and Groundhog Flatpak builds enable FIPS. |
| Prerequisite | `feat/fips-signing-route` stays a feature branch for now. Its test gate must be fully green before client work starts; client work then stacks on the branch. |
| Discovery (confirmed 2026-12-20) | Dial-out only: client apps read adverts, dial out, publish nothing and accept no inbound connections. The user accepts this with or without STUN. Default without STUN (`stun_servers: []`); a user setting turns STUN on. C0 decides the final default (4.3.1). |

### Recommended by this plan

| Topic | Decision | Alternative, and why rejected |
|---|---|---|
| Node per app | Each app process embeds its own node through one process-wide owner. Metadesk reuses the node it already runs. | A shared system `fipsd` reached over the TUN. Rejected: needs root or `CAP_NET_ADMIN` to install, has no `.fips` name lookup on Windows, and does not exist inside the Gnostr and Groundhog Flatpak sandboxes. An embedded node needs only ordinary network access, which both manifests already grant. |
| Where the node owner lives | A new plain-C helper beside `libfipsnode` in `fipsd/` (working name `fipsnode_app`). | Inside `nostr_nip46_fips`. Rejected: node ownership is not a NIP-46 concern, and the one node must also be available to any later non-signing use in the same process. Per-app copies were rejected because Grotto, Signet and Metadesk already each carry their own copy of this logic. |
| Route rule | Valid FIPS link: use FIPS. Not a FIPS link: relays, as today. Malformed FIPS fields: fail. Never fall back to relays on its own. | Automatic fallback to the link's `relay=` values. Rejected: it silently moves traffic onto relays for a user who chose a mesh signer, and it reopens the replay path that pinning closed. |
| Groundhog | Keep Groundhog's own `GhNip46Session` and give it the door client as a transport, through a new standalone exchange entry point. | Replace Groundhog's session with the core session for FIPS accounts. Rejected: it would give FIPS accounts different timeout, progress and error behaviour from relay accounts and bypass Groundhog's tests. |
| QR pairing | Stays relay-only. | None available: the adapter rejects `nostrconnect://` and QR sessions (section 3.1). |
| `nostr-gobject` wrapper | Not touched. | Add FIPS to `GNostrNip46Client`. Rejected: nothing in `apps/` or `gnome/` calls it. |

## 3. Current state

Everything in this section was checked against the code on the baseline branch unless marked otherwise.

### 3.1 The client that already exists

- **Call order**: `nostr_nip46_client_new`, then `nostr_nip46_fips_client_attach(session, running_node)`, then `nostr_nip46_client_connect` with a FIPS bunker link, then an explicit `nostr_nip46_client_start`, then `connect_rpc` before other requests (`nips/nip46/include/nostr/nip46/nip46_fips.h:68-72`, `nip46_client.h:193-200`).
- **Node ownership**: the adapter borrows a running node, never stops it and never adds peers. The host must keep the node alive until the session has drained and been freed.
- **Route selection in the core**: an attached session uses only FIPS and ignores `relay=`. An unattached session ignores `fips=`; a link with only a FIPS address then fails at start for lack of relays (`nip46_session.c:875-924`).
- **Bunker links only**: the strict parser rejects `nostrconnect://`, and QR session creation rejects attached sessions (`nip46_session.c:4605-4611`, `4690-4696`; probe report, lines not re-read by me).
- **Timing** (probe report of `door_client.c`, not re-read by me): mesh dial capped at 2 seconds; 120 seconds for `connect`, 60 seconds for other requests; one reused socket; no replay of a sent request after a drop.
- **Failure classes**: `TRANSPORT`, `TIMEOUT`, `PROTOCOL`, `DENIED` (`nip46_client.h:160-167`). A signer that refuses a request because of pinning answers `OK true` and sends no reply, so the client sees `TIMEOUT`, not `DENIED`.
- **The exchange seam** is transport-neutral: "send this signed request event to `npub:port`, hand back reply events" (`NostrNip46ClientExchangeOps`, `nip46_client.h:171-191`). Today it can only be installed on a core session.
- **Build**: `nostr_nip46_fips` is a static CMake target, installed without a pkg-config file, gated by `BUILD_NIP46_FIPS` (default off), Linux and macOS only (`CMakeLists.txt:298-301`, `nips/nip46/cmake/Nip46Fips.cmake`). It requires `libfipsnode` ABI 6 or newer.

### 3.2 The node

- One node per process: a second `fips_node_create` fails with `EBUSY` (`fipsd/include/fips/node.h:30`, `172`).
- A host supplies YAML, an optional 32-byte key, an optional state directory, then creates and starts the node. Peers are added at run time with `fips_node_peer_add`; reachability is visible through `fips_node_peer_status` (`node.h:124-192`, `283-323`).
- Three hosts already repeat the same sequence of "read key file, read YAML, create, start, stop, destroy": `apps/grotto/src/bunker_fips.c:39-169`, `signet/src/signetd_main.c:594-657`, and Metadesk's `src/core/fips_embed.c`.
- Metadesk's built-in node profile is a UDP transport found through Nostr relay rendezvous plus a STUN server, with no peers until one is admitted by name (`metadesk/src/core/fips_embed.h:89-102`). It ships no default STUN server.

### 3.3 Gnostr

- Uses the core session directly. A pasted bunker link runs `client_new`, `client_connect`, `client_set_secret`, `connect_rpc`, `get_public_key_rpc` on a worker (`apps/gnostr/src/ui/gnostr-login.c:1266-1300`). It never calls `client_start`; the first request starts the relay pool.
- The session is handed to the signer service, which signs on a `GTask` worker and does not pass cancellation into the request (`apps/gnostr/src/ipc/gnostr-signer-service.c:795-972`, probe report).
- Credentials are in GSettings: `nip46-client-secret`, `nip46-signer-pubkey`, `nip46-relays` (`gnostr-signer-service.c:1125-1129`). Restore builds a fresh session from these with no link and no `connect_rpc` (`:1169-1207`).
- Links `nostr_nip46_core` only (`apps/gnostr/CMakeLists.txt:290-292`).

### 3.4 Groundhog

- Does not use the core session. `GhNip46Session` builds, encrypts and correlates its own events and sends them through Groundhog's relay layer (`gnome/groundhog/src/identity/gh-nip46-session.c:378-409`, `512-537`).
- Requires one to four relays in the pair dialog, the session and the stored credential (probe report: `gh-nip46-pair-dialog.c:609-675`, `gh-nip46-credentials.c:62-70`).
- Credentials are a version-1 JSON record in Secret Service or the macOS Keychain, with a `relays` field and no place for a FIPS address.
- Built only with `BUILD_GROUNDHOG` (default off). Declared version 0.14.0.

### 3.5 nostr-homed

- `provider_nip46.c` uses the core session with a stored bunker link: `set_secret`, `client_connect`, `client_start`, `connect_rpc` (`gnome/nostr-homed/src/auth/provider_nip46.c:182-242`). `provider_nip46_qr.c` is the QR variant.
- **Not established**: which process this provider runs in. If it is loaded into a PAM module, that process must not embed a node. Declared version 0.9.0.

### 3.6 Metadesk

- Consumes nostrc as an installed SDK through pkg-config, not as a submodule. It requires `libfipsnode` ABI 3 or newer (`metadesk/meson.build:823-836`) and its release pins predate the adapter (probe report: `.github/workflows/release.yml:23-25`).
- `MdSigner` has a NIP-46 backend on the core session: `client_new`, `client_connect`, `client_start`, `connect_rpc` (`src/core/signer.c:401-428`).
- Host and client each open one embedded node with a separate persistent per-role node key, not the account key (probe report: `src/core/fips_embed.c:142-171`). `MdFipsEmbed` holds the `fips_node *` privately (`fips_embed.c:321-322`); no accessor exists.
- **Ordering**: the host creates its NIP-46 signer (`src/host/main.c:1749`) before it opens the node (`:1938`). The client does the same (`src/client/main.c:1895`, `1941`).
- **Pairing runs elsewhere**: `md_nip46_pair` is called from the GTK manager, the macOS manager and the host's account CLI (`src/manager/pair-dialog.c`, `src/macos_manager/identity_model.m`, `src/host/account_cli.c`), which are not the process that signs.
- Existing Metadesk beads that touch this: `md-yqcl.7` (node identity when the signer is remote), `md-2atq` (manager pairing), `md-vysj` (saved pairing never re-sends `connect`).

## 4. Design

### 4.1 Consequences of route pinning for clients

This is the constraint the rest of the design follows from. A signer records, at pairing, the mesh node the client paired from, and afterwards answers that client key only from that node. Three consequences:

1. **The node key must be persistent.** An app that loses or regenerates its node key has to pair again. The helper in 4.3 therefore never runs with an ephemeral key.
2. **Pair from the process that will sign.** A pairing made by one process and used by another with a different node key gets no replies. This breaks Metadesk's current split, where a manager pairs and the host signs (4.7).
3. **The failure is silent on the wire.** The client sees a timeout. User-facing messages for a FIPS timeout must say that the pairing may need to be repeated.

### 4.2 Adapter additions (`nips/nip46`)

- **pkg-config file** for `nostr_nip46_fips`, requiring the NIP-46 core and `libfipsnode`. Metadesk cannot consume the adapter without it.
- **Standalone exchange**: one new entry point that returns the door client's `NostrNip46ClientExchangeOps` and its context bound to a running node, without a core session. `client_attach` becomes a thin caller of it. The contract is the one already documented on the ops structure: synchronous, may be called concurrently, never retries a sent request, `stop` fences, `destroy` runs once.

Both are additive. No existing signature changes.

### 4.3 Shared node owner (`fipsd`, working name `fipsnode_app`)

A static plain-C library beside `libfipsnode`, with one public header. No GLib, so nostr-homed and non-GTK hosts can use it.

Responsibilities:

- **One node per process.** Reference-counted acquire and release. The first acquire creates and starts the node; later acquires return the same one. The last release stops and destroys it. An acquire with incompatible options fails instead of creating a second node.
- **Key persistence.** Loads the node key from an owner-only file, creating it on first use. Refuses a key file that is a symlink or is readable by others, as Grotto does today (`bunker_fips.c:39-61`).
- **Default locations.** State and key under the app's XDG state directory, per app id. Two apps on one machine therefore have different node identities.
- **Profile.** Uses a caller-supplied YAML if given; otherwise a built-in outbound-only client profile (no listener). Discovery defaults are in 4.3.1.
- **Bringing a signer into reach.** Adds the signer's node as a peer and waits, with a deadline and cancellation, until the node reports it reachable. This exists because the adapter caps its own dial at 2 seconds and never adds peers; a cold node needs longer than that to find a peer.
- **Borrowed access** to the `fips_node *` for `client_attach` or the standalone exchange.

It does not parse links, hold NIP-46 state or decide routes.

#### 4.3.1 Discovery defaults

What the reference apps do (read from `btcforplebs/meshign` at `7953c5c` and `fips-signer-kit` at `38ce7be`):

- Meshign embeds no node. It relies on the FIPS Node app. The kit's `meet/1` rule (`docs/MEET.md`) has a phone read public node adverts (kind 37195, `d=fips-overlay-v1`) from `wss://relay.damus.io`, `wss://nos.lol`, `wss://temp.iris.to` and `wss://relay.btcforplebs.com`, read-only. The phone never publishes an advert and uses no STUN; it dials out to a public node chosen by a shared ranking, and two phones meet there.
- FIPS Node's status example lists `wss://offchain.pub` and `wss://relay.damus.io` as discovery relays, and two "recommended" public bootstrap peers.
- In-tree `fipsd` already has schema defaults: advert and DM relays `wss://nos.lol` and `wss://offchain.pub`; STUN `stun.l.google.com:19302`, `stun.cloudflare.com:3478`, `global.stun.twilio.com:3478` (`fipsd/src/config/node.c:77-79`).
- Armada (`https://soapbox.pub/armada`, confirmed by the user): Soapbox's community chat app. It talks to ordinary Nostr relays (its page lists `nos.lol`, `relay.primal.net`, `relay.ditto.pub` and others) and offers Tor for self-hosting. It has no mesh, peer-to-peer or STUN code, so it gives no data point for mesh discovery.

Recommendation: the client profile follows the phone pattern. It reads adverts and dials out; it publishes no advert and so needs no STUN server. Default advert relays are the union of the in-tree defaults and the `meet/1` list, overridable by the user. This keeps a client reachable from Meshign-style signers, which also only dial out, and avoids announcing a desktop app's node to relays.

Confirmed by the user on 2026-12-20, with STUN left open. STUN default: off, with a user setting to turn it on (the client still publishes nothing). If C0 finds that a client without STUN cannot reliably reach a signer behind NAT, through a direct path or a public node, the default becomes STUN on, using the in-tree server list.

What in-tree `fipsd` does today (read 2026-12-20): with Nostr rendezvous on and a UDP transport, the node sends STUN queries every time the transport binds, whether or not it advertises (`fipsd/src/nostr/traversal_io.c:536-558`). STUN is also how a node that starts a hole punch learns the public address it puts in its offer (`traversal_io.c:213-270`). A no-STUN client must therefore set `node.rendezvous.nostr.stun_servers: []` and `advertise: false`; validation allows this because it only requires STUN for publishing NAT adverts (`fipsd/src/config/validate.c:105-108`). The cost is that the client's punch offers carry only its LAN addresses.

Checked in C0 (6.1): the node reads adverts without publishing; it can dial unconfigured public nodes only with `policy: open` and has no `meet/1` ranking; mesh routing reaches a non-adjacent signer through public nodes; without STUN, no direct punched path forms to a signer behind NAT. The default stays STUN off.

Grotto and Signet keep their own node code in this plan. Moving them onto the helper is a possible follow-up, not a prerequisite.

### 4.4 The route rule and what each app must store

Each app applies the same rule when it receives a pairing link, using `nostr_nip46_uri_parse_fips_link` (`nip46_uri.h:33-44`):

| Link | Build has FIPS | Build has no FIPS |
|---|---|---|
| FIPS address only | FIPS | Error: this build cannot use mesh signers |
| FIPS address and relays | FIPS | Relays, as today |
| Relays only | Relays | Relays |
| Malformed FIPS fields | Error | Error |

Each app stores, with the existing credential: the route, the signer's node npub and the port. Relays from a dual link are stored too, for a possible later explicit "use relays" action, but are not used automatically.

Restore needs care: an attached core session requires a valid FIPS bunker link at `client_connect`, and Gnostr restores today with no link at all. The app must rebuild a link from the stored signer key, node npub and port. C0 (6.1): the strict parser accepts it without a `secret`; the minimal form is `bunker://<signer hex>?fips=<npub>&fips_port=<port>`.

### 4.5 Gnostr

- **Pairing** (`gnostr-login.c`): classify the link; for FIPS, acquire the node, bring the signer into reach, attach, then the existing sequence plus an explicit `client_start`. Progress text distinguishes "finding the signer on the mesh" from "waiting for approval".
- **Signer service** (`gnostr-signer-service.c`): holds the node reference for as long as the session lives and releases it only after the session is freed. Restore follows 4.4. Passes the task's `GCancellable` into the request through a cancel handle, since a FIPS request can wait up to 60 seconds.
- **Settings**: two new GSettings keys for the signer's node npub and port. The existing keys are unchanged.
- **UI**: the account view shows which route a remote signer uses. The QR tab is unchanged. Wording and widget choices to follow the GNOME HIG.
- **Build**: a Gnostr option, default off, that requires `BUILD_NIP46_FIPS`. Without it Gnostr compiles exactly as today. The Flatpak manifest (`apps/gnostr/flatpak/org.gnostr.Client.yaml`) turns it on; it already shares the network, which is all an embedded node needs.

### 4.6 Groundhog

- `GhNip46Session` gains a second transport: for a FIPS account, each request is handed to the standalone exchange on a worker thread, and reply events are passed back to the existing response path on the main context. Encryption, correlation, timeouts and error mapping stay in Groundhog.
- The one-to-four-relay requirement is relaxed to "relays, or a FIPS address" in the pair dialog, the session and the credential check. Relay URL policy checks do not apply to a FIPS address.
- The credential record gains an optional FIPS field. An older Groundhog will reject such a record; that is a downgrade limitation to document, not a migration.
- Progress signals that today mean "accepted by a relay" need a defined meaning on FIPS (written to the signer's connection).
- QR pairing is unchanged.
- The Flatpak manifest (`gnome/groundhog/packaging/flatpak/org.nostr.Groundhog.yml`) enables the option.

### 4.7 Metadesk

- **Build**: a new Meson option, default off or auto, that requires the NIP-46 signer, the embedded node, `libfipsnode` ABI 6 and the new pkg-config file. Off on Windows, where the adapter does not build. The nostrc release pins move to a commit that contains the adapter, which requires that commit to be reachable (section 7).
- **Node access**: `MdFipsEmbed` gains an accessor for its node. Metadesk does not use the `fipsnode_app` helper; it already owns its node and key.
- **Ordering**: signer creation moves after the node opens, or attaches late, in both host and client.
- **Pairing**: because of 4.1, a FIPS pairing must be made by the host or client process, not by a manager with its own node. The manager asks the running host (or client) to pair and shows its progress and result. The request channel between manager and host is to be chosen in Metadesk from what already exists between them; this overlaps `md-2atq`.
- **Daemon route**: when Metadesk uses a system `fipsd` instead of its embedded node, FIPS signing is unavailable and the signer uses relays.

### 4.8 nostr-homed

In scope: C0 (6.1) found that the provider runs in the long-lived `nostr-authd` daemon. If so, the same pattern as Gnostr's restore path applies, with the helper's key and state under the daemon's state directory. If the provider is loaded into arbitrary processes, homed is dropped from this plan.

### 4.9 Failure behaviour

| Situation | Behaviour |
|---|---|
| Signer's node not reachable within the deadline | Fail with "signer unreachable over the mesh". No relay fallback. |
| Request times out | Fail; message notes the pairing may need repeating (4.1). |
| Connection drops mid-request | That request fails; the next one dials again. Nothing is resent. |
| Node cannot start (bad profile, key file refused) | FIPS accounts are unavailable; relay accounts are unaffected. |
| Account removed or app exits | Session stopped and freed first, node reference released after. |

## 5. File impact

| Area | Files | Change |
|---|---|---|
| Adapter | `nips/nip46/include/nostr/nip46/nip46_fips.h`, `nips/nip46/src/fips/door_client.c`, `nips/nip46/cmake/Nip46Fips.cmake`, new `.pc.in`, `nips/nip46/tests/test_nip46_fips.c` | Standalone exchange, pkg-config, tests |
| Node owner | new header under `fipsd/include/fips/`, new source and tests under `fipsd/`, `fipsd/cmake/` | New helper library |
| Gnostr | `apps/gnostr/src/ui/gnostr-login.c`, `apps/gnostr/src/ipc/gnostr-signer-service.c`, GSettings schema, `apps/gnostr/CMakeLists.txt`, `apps/gnostr/tests/` | Route rule, persistence, option, tests |
| Groundhog | `gnome/groundhog/src/identity/gh-nip46-session.c` and headers, `gh-nip46-credentials.c`, `gnome/groundhog/src/ui/gh-nip46-pair-dialog.c`, `gnome/groundhog/CMakeLists.txt`, tests | Second transport, relaxed relay rule, credential field |
| nostr-homed | `gnome/nostr-homed/src/auth/provider_nip46.c`, `CMakeLists.txt` | Conditional |
| Metadesk | `src/core/signer.c`, `src/core/fips_embed.{c,h}`, `src/core/nip46_pair.c`, `src/host/main.c`, `src/client/main.c`, `meson.build`, `meson_options.txt`, release workflow pins | Separate repository |
| Versions | `VERSION_MANIFEST.md` and each component's version source | Section 7 |

## 6. Work items

| ID | Item | Depends on |
|---|---|---|
| P0 | Test gate fully green on `feat/fips-signing-route` (macOS and Linux lanes); the branch is not merged | none |
| C0 | Investigation: discovery behaviour listed in 4.3.1; restore link without a secret; what a signer node's profile must allow for an unknown client node to connect; which process hosts homed's provider; confirm Groundhog's transport seam; reuse of the two-node test fixture from `test_nip46_fips.c` | P0 |
| C1 | Adapter additions (4.2) | C0 |
| C2 | Node owner helper (4.3) | C0 |
| C3 | Gnostr (4.5) | C1, C2 |
| C4 | Groundhog (4.6) | C1, C2 |
| C5 | nostr-homed (4.8), only if C0 allows | C1, C2 |
| C6 | Metadesk (4.7), in Metadesk's beads | C1, and the nostrc commit being reachable |
| C7 | Affected-test gate and Nostr protocol review | C3, C4, C5 |
| C8 | Owner-run interop: each app against Grotto on a second machine, and against Meshign | C3 onwards |

C3, C4 and C5 can run in parallel. C6 can start once C1 lands.

### 6.1 C0 findings (2026-12-20)

Source reading at `ff044db60`, by four read-only probes, with key claims re-checked. Nothing was run against live relays or real NATs; C2 and C8 must confirm the network behaviour.

**Discovery without publishing.** Works. Rendezvous starts on `node.rendezvous.nostr.enabled`, not on `advertise`. The node subscribes to kind 37195 `d=fips-overlay-v1` adverts on `advert_relays` either way, and `publish_local` returns at once when `advertise` is false (`fipsd/src/assembly.c:114-137`, `fipsd/src/nostr/runtime.c:585-587`). A peer configured as npub only with `via_nostr: true` is resolved from its advert and dialled (`fipsd/src/config/validate.c:96-103`, `fipsd/src/nostr/driver.c:160-220`). Not publishing still leaves some outbound Nostr traffic: relay AUTH and NAT-traversal signalling (`runtime.c:1117`, `1508-1514`).

**Choosing public nodes.** `node.rendezvous.nostr.policy` is `disabled`, `configured_only` (default) or `open` (`fipsd/src/config/node.c:70`). Only `open` dials advertised nodes the client was not configured with, bounded by `open_discovery_max_pending` and `advert_cache_max_entries`, in arrival or cache order (`runtime.c:326-411`). There is no `meet/1`-style shared ranking in-tree. Clients and signers need not meet at the same public node, because the mesh routes between them (next point). The helper (C2) must choose between `open` with a low cap and a shipped list of `configured_only` bootstrap peers.

**Routing through a public node.** Supported. `fips_stream_connect(npub, port)` needs neither a configured nor an adjacent destination. The session handler looks up the destination's coordinates, and forwarding uses a direct peer, then a Bloom-filter candidate, then a tree neighbour; intermediate nodes forward traffic not addressed to them (`fipsd/include/fips/node.h:476-482`, `fipsd/src/node/handlers/session.c:505-516`, `fipsd/src/node/dataplane/forwarding.c:23-58`). The helper's "bring the signer into reach" step should wait for a route, not call `fips_node_peer_add` on the signer.

**STUN.** An empty `stun_servers` list is valid for a client that does not advertise. The path is marked observed with LAN addresses only (`traversal_io.c:525-559`, `validate.c:87-108`). Without STUN, a direct punched path from a client behind NAT to a signer behind NAT does not form. The signer punches only toward addresses in the client's offer, and drops packets from an unlisted public IP before the state machine sees them (`traversal_io.c:190-219`, `567-585`). Consequence: without STUN, traffic to a NAT'd signer always goes through public nodes. **Decision under 4.3.1: the default stays STUN off.** Routing through public nodes is supported, so the C0 criterion for switching is not met. C2 adds an integration test for the routed path, and C8 checks it on real networks. If either fails, the default becomes STUN on.

**Restore link without a secret.** Accepted. The strict parser requires a 64-hex signer key, exactly one `fips=` npub, and either `fips_port=` (1-65535) or at least one `fips_addr=` (up to four, private or ULA, port 80 if only hints are given). `secret=` is optional (`nips/nip46/src/core/nip46_uri.c:147-277`). Minimal form: `bunker://<64 hex>?fips=<npub>&fips_port=<port>`. For an attached client, `client_connect` only configures the endpoint and sends no RPC (`nip46_session.c:870-895`). Gnostr restore therefore stores the node npub and port and rebuilds this link. No `connect` RPC is needed while the signer still has the pairing.

**Signer admission.** Open by default. The inbound handshake checks `accept_connections` and the peer ACL, not the YAML `peers` list. Unmatched peers are allowed unless a deny-all rule exists (`fipsd/src/node/handlers/handshake.c:894-921`, `fipsd/src/node/acl.c:248-255`). Pairing checks then run in the signer (`apps/grotto/src/bunker_service.c:513-535`, `signet/src/nip46_server.c:765-830`). Grotto and Signet ship no default node profile; the operator supplies it (`GROTTO_FIPS_NODE_YAML`, Signet `[fips] node_yaml`). For dial-out-only clients to reach a signer, that signer's node must itself be on the public mesh, either advertising or connected to public nodes. New risk: Signet running without a store keeps bindings in memory only, so after a Signet restart a FIPS client gets timeouts until it pairs again (`signet/src/nip46_server.c:345-358`).

**nostr-homed host process.** The long-lived daemon `nostr-authd` (`nostr-authd.service`) hosts both NIP-46 providers through the auth broker (`gnome/nostr-homed/src/auth/auth_broker.c:844-847`, `gnome/nostr-homed/CMakeLists.txt:385-406`, `956-970`). `pam_nostr` is a socket client of the broker, not a provider host. C5 is in scope: the node lives in `nostr-authd`, with state under its state directory.

**Groundhog seam.** Clean, but not drop-in synchronous. Requests leave in `pump_requests()` through `send_on_scope()` / `gh_relay_scope_send_event()` (fallback `gh_relay_publish_start()`). Replies enter at `scope_update_inner()` on `GH_RELAY_NOTICE_EVENT`, which validates, decrypts and matches `pending` (`gnome/groundhog/src/identity/gh-nip46-session.c:508-623`, `961-1035`). Groundhog runs on its GLib main context, so C4 must call `exchange()` from a worker and marshal replies back to that context. `auth_url` replies are intermediate, not terminal.

**Two-node fixtures.** `nips/nip46/tests/test_nip46_fips.c` forks two children (no exec). Each starts one node, and the listener port goes over a pipe (`:95-113`, `1324-1368`). A new client case can sit beside `real_client()`. Grotto's `test-bunker-fips.c` spawns `grotto-daemon` on a private bus and creates its own client node (`apps/grotto/tests/test-bunker-fips.c:704-776`). App tests can reuse either.

## 7. Risks and versioning

### Risks

- **The baseline is not on `master`.** All of this builds on an unmerged, unpushed feature branch whose Meshign interop has never been run. P0 makes its test gate green first. Metadesk pins nostrc by commit, so it cannot start until the branch is at least pushed.
- **Mesh-level compatibility with Meshign's FIPS Node is still untested** (`nostrc-bjeh5`). If it fails, these clients still work against Grotto and Signet but not against Meshign.
- **Signer-side admission is unknown.** Whether a Grotto or Signet node accepts a link from a client node it has never seen depends on the profile it was given. If it does not, pairing cannot begin. C0 (6.1): admission is open unless a deny-all ACL is set, but the signer's own node must be on the public mesh; operators supply that profile.
- **Rendezvous exposes metadata.** A client node that finds peers through relays announces its node identity to those relays. The node key is separate from the user's key, but the user should know mesh signing is not relay-free at the discovery layer.
- **Cold-start latency.** First contact needs discovery before the first request. The UI must show progress and the deadline must be generous enough to avoid false failures.
- **Pinning lockout.** A lost node key means pairing again, with only a timeout as the symptom.
- **Gnostr stores its NIP-46 client secret in GSettings in plain text.** This predates this work and is not changed here; it deserves its own bead.
- **Flatpak builds** enable FIPS, so the Flatpak users get it first. A fault in the node affects them even if they never use a mesh signer, unless the node starts only when a FIPS account exists. The helper therefore starts the node on first acquire, not at app start.

### Versioning

| Component | Change | Class |
|---|---|---|
| NIP-46 (`nips/nip46`) | New entry point, new pkg-config file | Minor |
| fipsd / libfipsnode | New helper library and header; no ABI change to `libfipsnode` | Minor |
| Gnostr | New optional feature, new settings keys | Minor |
| Groundhog (0.14.0) | New optional feature, additive credential field | Minor |
| nostr-homed (0.9.0) | New optional feature, if done | Minor |
| Metadesk | Decided in Metadesk | n/a |

Whether each folds into an already-unreleased version is decided per bead against `VERSION_MANIFEST.md`.

## 8. Verification

- **No real network.** All automated tests use two embedded nodes in one test, as `nips/nip46/tests/test_nip46_fips.c` and `apps/grotto/tests/test-bunker-fips.c` already do. Because of the one-node-per-process limit, C0 must confirm how those fixtures host two nodes and reuse that.
- **Adapter**: the standalone exchange passes the same client tests as the attached form.
- **Node owner**: acquire and release counting; second acquire returns the same node; key file created owner-only and refused when a symlink or group-readable; same key after restart; wait-for-peer honours deadline and cancellation.
- **Per app**: pair over FIPS against an in-test signer; restart and sign without pairing again; each row of the route table in 4.4; no relay connection is opened for a FIPS account; removal stops the session before the node; a build with the option off is unchanged.
- **Pinning from the client side**: a client whose node key changed gets a timeout and the repair message.
- **Manual (C8)**: owner-run, with real devices.
- Each bead reports what actually ran, per `AGENTS.md`.

## 9. Open questions

None. Discovery defaults were confirmed on 2026-12-20 (4.3.1). Armada is Soapbox's relay-based chat app and has no mesh discovery to copy.

## 10. References

- Signer-side plan: `docs/plans/fips-signing-route-2026-12-18.md`; findings: `docs/plans/fips-signing-route-w0-findings.md`
- Epic `nostrc-r61m6`; pinning `nostrc-314qm`; interop `nostrc-bjeh5`
- Embedded node and system TUN comparison: `docs/designs/fips-embedded-ipv6-spike-2026-12-11.md`
- Groundhog remote signer plan: `docs/plans/groundhog-nip46-remote-signer-2026-10-07.md`
