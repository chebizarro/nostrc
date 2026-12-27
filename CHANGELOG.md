# Changelog

All notable changes to this project will be documented in this file.

## [Unreleased]

- libnostr 2.6.0: opt-in dial admission for discovered relays. Resolve and
  check each candidate on every connection attempt, then dial a checked
  numeric address without changing the verified TLS hostname (nostrc-09y76).
- libnostr 2.7.0: `nostr-auth-session.h`, the NIP-42 client session without a
  connection, for transports that do not use NostrRelay. It holds refused
  requests per subscription or event id and retries each once after the
  relay accepts the AUTH. Groundhog's relay scopes and publishes now use it,
  so its libsoup/Tor and libwebsockets connections authenticate the same way;
  their AUTH events gain a per-attempt `nonce` tag (nostrc-090as).
- Groundhog 0.15.0: the DM inbox fetches older messages from a relay over the
  connection it already has open. Before, each older page opened a new
  connection, with its own TLS or Tor handshake, and could ask for another
  sign-in on a relay that requires one. Now one sign-in covers the whole
  fetch (nostrc-qp24.4.11).

### Groundhog 0.14.0

Buzz support is preliminary in the 0.14.0 alphas. Attachments have not been tested
against a Buzz relay with object storage, and read-state sync has not been
tested with another Buzz client (`nostrc-dsdu3.22`).

- The Ubuntu and Debian package is now `groundhog-messenger`. The old name,
  `groundhog`, belongs to an unrelated game in the Ubuntu and Debian archives,
  and system updates could replace Groundhog with it. Installing the new
  package removes the old one and keeps your data; the `groundhog` command is
  unchanged. If you put `groundhog` on hold, run
  `sudo apt-mark unhold groundhog` first (nostrc-fi7v8).
- Upgrading the Ubuntu and Debian packages from 0.12.0-alpha8 or
  0.12.1-alpha8 no longer stops halfway at `libgrotto-panels-0-0`
  (nostrc-ka9mw).

- Add a Buzz relay as a Workspace. Sign in with your account, use a relay
  invite to join, and browse or join channels. Send, edit, react to and delete
  messages, follow threads, search channels, and start or hide Workspace DMs.
  Channel and Workspace administrators can manage channels, members, roles
  and invites according to their permissions.
- Workspace DMs and media are not end-to-end encrypted. The Workspace's relay
  can read them. Groundhog supports one attachment per message. Presence and
  typing sharing are off by default and can be enabled per Workspace; the
  thread pane does not send thread-scoped typing (`nostrc-dsdu3.19`).
- Forum channels support posts, comments and votes. Votes cannot be withdrawn
  (`nostrc-dsdu3.21`). Workflow channels show relay-signed output only. Run
  status, approvals and triggering are not available: the pinned Buzz server
  does not emit the events needed to support those flows (`nostrc-dsdu3.20`).
- Syncing read state with other Buzz clients requires the relay's `buzz_v1`
  API, which is off by default. Without it, Groundhog keeps read state locally.
- The encrypted account store upgrades to schema v16. Groundhog 0.13.x
  cannot open the upgraded store. Keep a pre-upgrade encrypted backup if
  you may need to roll back.

### Released
- Groundhog 0.14.0-alpha2 (`groundhog-v0.14.0-alpha2`, 2026-12-18): packaging
  fixes for Ubuntu and Debian, with no change to the app. The package is now
  `groundhog-messenger`, so system updates no longer replace Groundhog with
  the unrelated `groundhog` game (nostrc-fi7v8), and upgrading from 0.12.x no
  longer stops at `libgrotto-panels-0-0` (nostrc-ka9mw). If you put
  `groundhog` on hold, run `sudo apt-mark unhold groundhog` first
  (nostrc-6fnmu).
- Groundhog 0.14.0-alpha1 (`groundhog-v0.14.0-alpha1`, 2026-12-16):
  preliminary Buzz relay support (Workspaces); see the limits under
  "Groundhog 0.14.0" above. The encrypted account store upgrades to schema
  v16, which Groundhog 0.13.x cannot open: back it up first. A relay
  connection whose messages arrive faster than Groundhog reads them now
  pauses instead of closing (nostrc-z8q29).
- Groundhog 0.13.1-alpha3 (`groundhog-v0.13.1-alpha3`, 2026-12-07): fixes
  0.13.1-alpha1 and -alpha2 on Ubuntu 24.04, where messages to other people,
  issue reports and NIP-29 group joins were never sent (nostrc-o7o3m).
- Groundhog 0.13.1-alpha2 (`groundhog-v0.13.1-alpha2`, 2026-12-05): the
  Debian, Ubuntu, Fedora and Nix packages now include voice and video calls
  (GStreamer WebRTC and libnice build and runtime dependencies), and every
  package recipe sets `GROUNDHOG_REQUIRE_CALLS` so a build can no longer drop
  calls silently (nostrc-98a7w).
- Groundhog 0.13.1-alpha1 (`groundhog-v0.13.1-alpha1`, 2026-12-04), with
  Grotto 0.13.1-alpha1 and grotto-panels 0.1.2: packages for Ubuntu 24.04
  and 26.04, Debian 13, Fedora 42 and Arch Linux (x86_64 and aarch64), plus
  a Groundhog Flatpak. First release with NIP-AC voice and video calls, but
  only the Arch packages and the Flatpak include them; the Debian, Ubuntu and
  Fedora packages were built without calls (nostrc-98a7w).
- fipsd 0.1.0 (`fipsd-v0.1.0`, 2026-11-20): first release of the C FIPS
  daemon and its components (libfips-core, libfipsnative, fipsctl, fipstop,
  fips-gateway, fips-ble-agent, all 0.1.0), wire-compatible with upstream
  `jmcorgan/fips@6aa80504`. It includes the deep optimization pass
  (nostrc-u19cz):
  - OpenSSL EVP ChaCha20-Poly1305;
  - crypto on dedicated threads, with worker-side UDP send and fused inbound
    opens;
  - Linux `recvmmsg`/`sendmmsg`/GSO batching;
  - batched native delivery;
  - cached timer deadlines.

  C↔C loopback goodput rose from about 600 to 800–1,300 Mbit/s on an M4 Max,
  and from about 500 to 1,000–1,160 Mbit/s on a Linux aarch64 VM. CPU per
  datagram at 100 Mbit/s fell by about a third.
  See `fipsd/docs/release-notes-0.1.0.md`.

### Added
- Groundhog: one-to-one voice and video calls over NIP-AC (nostrc-mqrgk).
  Signalling uses ephemeral kind 21059 gift wraps of kinds 25050–25055 sent
  to each person's kind 10050 inbox relays; media uses GStreamer webrtcbin
  (Opus, VP8 or H.264, DTLS-SRTP) with STUN/TURN settings, a relay-only mode
  and no local network addresses unless Allow Local Network is on. Calls are
  unavailable in Tor mode. Built to interoperate with Amethyst and Nospeak;
  cross-client testing (nostrc-mqrgk.6) is still open. libnostr adds the
  call and ephemeral gift wrap kind constants; nip59 0.3.0 adds kind-selecting
  wrap, unwrap and validation APIs.
- `scripts/install-groundhog.sh` installs the newest Groundhog release with
  Grotto and grotto-panels: it picks the native packages for Ubuntu, Debian,
  Fedora or Arch (Flatpak elsewhere), verifies them against `SHA256SUMS` and
  installs them with apt, dnf or pacman (nostrc-ok40v).
- libnostr 2.4.0 (Unreleased): library-owned NIP-42 sessions (nostrc-7i6w).
  A per-relay, per-connection async signer (`nostr_relay_set_auth_signer_full`,
  cancellable `NostrRelayAuthRequest`, ON_CHALLENGE/ON_DEMAND policy) answers
  challenges off the reader thread with `["AUTH",...]`; the OK is correlated
  by AUTH event id (`nostr_relay_set_auth_result_callback_full`), a rejection
  is held until a new challenge or `nostr_relay_auth_start()`, and
  `nostr_relay_send_auth()` serves callers that sign themselves. Control frames
  carry a wire-order stamp (`NostrRelayFrameInfo`). SimplePool reissues a
  CLOSED REQ by reason (`NostrPoolRecovery`, `nostr_simple_pool_get_callback_info`).
  nostr-gobject 3.1.0 adds `GNostrRelay::auth-result`. See `docs/NIP42_SESSION.md`.
- fips-gateway 0.1.0 (Unreleased): ship the Linux gateway and opt-in systemd
  unit in Debian/RPM `fips-gateway` packages with libnftables dependencies;
  Arch includes them in `fipsd`, following upstream. Hosted Linux FIPS CI
  installs libnftables headers and builds the gateway; packaging smokes query
  the installed gateway and verify clean network teardown (nostrc-f586b).
- fipsd 0.1.0 (unreleased): packaging under `fipsd/packaging/` mirroring
  upstream fips -- Debian (`fipsd`, `libfipsnative0`, `libfipsnative-dev`),
  RPM, Arch, generated systemd units (`fipsd`, `fips-dns`, opt-in
  `fips-firewall` with upstream's `fips.nft`), tmpfiles/sysusers fragments
  for `/run/fips` and the `fips` group, an example `fips.yaml`, and a macOS
  `.pkg` with a launchd daemon. `cmake --install <build>/fipsd` now stages
  the whole payload (config example, conffiles, units, fragments, `fipsctl`
  and the DNS helpers when present); `FIPSD_GIT_REV` embeds the revision in
  exported-tree builds. The `fips-packaging` workflow builds and
  install-tests every format; `make-desktop-source-archive.sh` takes an
  archive name; `test-release-packaging.py` checks the recipes against the
  declared version (nostrc-iq1n9.5).
- libvault 0.7.0: `vault_file_export_nip94` / `vault_nip94_tags_free` project
  ONE vault file for a recipient who never holds the vault (interop alignment
  §2 A2). The file is read through the authenticated chunk reader with exact
  per-chunk epochs, re-sealed as one AES-256-GCM blob (random 96-bit nonce,
  128-bit tag appended, no AAD) under a fresh CSPRNG key that is independent of
  every ring and derived chunk key, uploaded through libblossom's signed PUT with
  the exact ciphertext hash pinned, and returned as NIP-17 kind-15 / NIP-94
  (PR #2437) tags: `x`, `ox`, `decryption-key`, `decryption-nonce` (lowercase
  hex, as Amethyst/Quartz emit), `encryption-algorithm` = `aes-gcm`, `file-type`,
  `size` and the descriptor URL. Not streamed: files above
  `VAULT_NIP94_MAX_EXPORT_BYTES` (64 MiB) are refused before any I/O, and upload
  failures are classified (hash mismatch, auth, size, I/O). No change to the
  vault format, grants or rings; libporthome's sealed-blob layout remains a
  future algorithm value (nostrc-v04jd.2).

### Fixed
- Groundhog: messages to other people, and issue reports, were never sent on
  Ubuntu 24.04 (0.13.1-alpha1 and -alpha2). A relay address without a path,
  such as `wss://relay.example.com`, was requested as `GET  HTTP/1.1` under
  libsoup 3.4; the relay answered 400, every recipient relay showed "Couldn't
  reach this relay" and the message stayed "Not sent yet · retrying". Relay
  and HTTP requests now ask for `/` (nostrc-o7o3m).
- libnostr 2.5.3 (Unreleased): the shared libwebsockets context uses its own
  log context instead of the process-wide one, whose unlocked reference count
  another libwebsockets context on another thread could corrupt until
  `lwsl_refcount_cx()` aborted; libnostr no longer resets the global
  libwebsockets log level on every connection (nostrc-e7ajy).
- Groundhog release packaging: the desktop packages build without FIPS,
  test-only targets no longer break non-testing builds, the Fedora job names
  the grotto-panels source by its version, the Nix flake adds
  `libsysprof-capture`, and the Groundhog RPM no longer claims grotto-panels'
  Control1 interface file. `SHA256SUMS` lists assets under the names GitHub
  publishes.
- libnostr 2.4.0 (Unreleased): SimplePool no longer re-REQs CLOSED
  subscriptions every <=200 ms: `auth-required:` is reissued once after a later
  AUTH OK on the connection, `rate-limited:`/`error:` on a backoff ladder, and
  terminal reasons (`blocked:`, `restricted:`, ...) only on reconnect
  (nostrc-7i6w, metadesk md-odg). `nostr_simple_pool_set_closed_backoff(pool, 0, ...)`
  now restores the default ladder. `nostr_event_copy()` no longer duplicates
  each tag's key. `gnostr_relay_get_authenticated()` turns TRUE on the relay's
  OK, not on send; `gnostr_relay_set_auth_handler()`/`gnostr_pool_set_auth_handler()`
  and `nostr_relay_auth()`/`_wait()` are deprecated. Superseded AUTH attempts
  are fenced at queue admission and connection leasing; signer templates use
  per-attempt nonces so same-second retries cannot consume an old OK. The pool
  snapshots subscriptions after waking and reconciling. Hand-written AUTH
  correlation accepts insignificant JSON whitespace, and all registered pools
  receive result wakes (no eight-listener limit). nostr-gobject discards stale
  queued AUTH results; NIP-11 auth-required publishes return `AUTH_REQUIRED`
  until AUTH is accepted, rather than sending EVENT ahead of signing/OK.
- libporthome 0.7.1: the PCS v1 manifest decoder now reports
  `PORTHOME_ERR_EPOCH` for nonzero chunk key IDs and PCS v2 dir-nodes,
  including through sealed decode, with NULL output. The zero-only rule
  applies to the v1 codec, not v2 dir-node per-chunk epochs. Other malformed
  input errors and all wire formats are unchanged (SV-A7, nostrc-v04jd.5).
- libnostr 2.1.2: SimplePool drains buffered EVENTs before EOSE/CLOSED
  notifications and subscription pruning, and no longer discards the event just
  beyond its per-subscription drain budget. Shutdown delivers accepted events;
  one-shot queries retain the event received by select and drain stored events
  before reporting a selected boundary (nostrc-chqxa).
- nostr-gtk's Meson build links against a shared or static CMake tree with
  `--no-undefined`: it takes nostr-gobject's closure from the build-tree link
  contract and NIP-34 by explicit artifact path, gives executables the
  executable-owned core as CMake does, and its tests find
  `tests/common`. macOS no longer links with `-undefined dynamic_lookup`.
- The GNostrGtk-1.0 GIR/typelib generates and loads: the scanner names both
  nostr-gtk DSOs by file name, preprocesses with the generated export headers,
  binds a static build's wrapper to the GNostr-1.0 nostr-gobject instead of a
  second copy, and under the Groundhog shared runtime links its probe with
  nostr-gobject's build-tree contract.
- nostr-gobject's build-tree link contract (`nostr-gobject-build-tree.pc`)
  records the run path of every shared library it lists, so contract-linked
  executables (including the GNostr and GNostrGtk scanner probes) start in a
  `BUILD_SHARED_LIBS=ON` Groundhog build instead of failing to find
  `libblossom.so.0`.
- marmot-gobject 1.5.1 builds hidden-by-default with `MARMOT_GOBJECT_API`
  annotations (unchanged export set). Marmot-1.0 GIR/typelib generation finds
  the libmarmot headers and, in static builds, scans a loadable wrapper library.
- nostr-gobject's Meson build links the real `libnostr.a`, `libnostr-json`
  and `libnostrgo.a` artifacts and archive closure of the selected CMake tree
  (`-Dcmake_build_dir`), and fails visibly when one is missing, instead of
  requesting pre-rename names or falling back to system libraries.
- Static bud02, libblossom, libporthome, libvault and libvault-marmot retain
  default visibility on public API definitions, allowing Groundhog's shared
  GObject layer to resolve those APIs from executable-supplied archives.
  Shared-library export sets and Windows static annotations are unchanged.

### Breaking library ABI changes
- nostr-gtk 2.0.0 no longer contains the Gnostr-coupled widgets, which
  depended on Gnostr app symbols (111 unresolved references) so that only the
  Gnostr executable could link or load `libnostr-gtk-1.0`. Removed from the
  library, its installed headers, `nostr-gtk.h` and the GNostrGtk GIR: the
  types `NostrGtkNoteCardRow`, `NostrGtkThreadView`, `NostrGtkProfilePane`,
  `GnostrNoteEmbed`, `NostrGtkMediaTextureLoader`, `NostrGtkMediaResourceClass`,
  `NostrGtkContentSubstType`, `NostrGtkMediaTextureRequestFunc`,
  `NostrGtkMediaTextureReadyFunc`, `NostrGtkLinkPreviewSetupFunc`,
  `ThreadNode`, `ThreadGraph` and `NoteCardBindingContext`; their
  `nostr_gtk_note_card_row_*`, `nostr_gtk_thread_view_*`,
  `nostr_gtk_profile_pane_*`, `gnostr_note_embed_*` and
  `note_card_binding_context_*` functions, `nostr_gtk_media_image_cache_size()`;
  and the headers `nostr-note-card-row.h`, `gnostr-thread-view.h`,
  `gnostr-profile-pane.h` and `gnostr-note-embed.h`. They are now internal
  Gnostr widgets (`apps/gnostr/src/widgets`). `libnostr-gtk-1.0` keeps the
  timeline view and tabs, composer, card visibility policy and NIP-05 API.
- nostr-gtk 2.0.0 hides implementation symbols in `libnostr-gtk-1.0.so.2` and
  `libnostr-gtk-portable-1.0.so.2`; rebuild dependent binaries. Installed
  functions and GTypes remain exported through `NOSTR_GTK_API` and
  `NOSTR_GTK_PORTABLE_API`, and `nostr_gtk_media_image_cache_size()` is now
  declared in `nostr-note-card-row.h`. In static-core ELF builds the portable
  DSO binds nostr-gobject, its NIP codecs and libnostr from the executable (as
  in Groundhog builds) instead of embedding private copies, so it cannot be
  loaded standalone by a process that does not provide them.
- nostr-gobject 3.0.0 hides implementation and embedded-archive symbols
  (SONAME `libnostr-gobject-1.0.so.3`); rebuild dependent binaries. Declared
  functions, GTypes, enum/flags types, error quarks and the signer proxy remain
  exported through `NOSTR_GOBJECT_API`; installed headers include the generated
  `nostr-gobject-export.h`.
- NIP-19, NIP-34, NIP-46 and NIP-59 are now 0.2.0; NIP-55L is 0.8.0;
  Communikeys is 3.0.0. All NIP library targets now compile hidden-by-default
  and export declared public APIs through package-owned generated headers.
  Rebuild consumers with the matching development headers; incidental private
  symbols are no longer an ABI. Unversioned NIP targets adopt the same boundary.
  NIP-55L daemon/Grotto gate consumers link its private static implementation
  closure rather than importing private permission/caller symbols from the
  GLib DSO; generated D-Bus bindings remain exported by that DSO.
- libnostr 2.0.0 and libnostr-json 2.0.0 export their declared public APIs
  instead of incidental implementation and embedded-archive symbols. Their
  shared-library ABI majors change from 1 to 2; rebuild dependent binaries.
- libgo 0.2.0 makes the same incompatible visibility change under pre-1.0
  versioning (SONAME remains 0). Rebuild consumers that depended on internal
  symbols; use the declarations in the installed public headers instead.
  The fiber runtime's weak interposition hooks remain supported in-tree.
- Public function signatures remain compatible. Consumers compiling these
  headers need the accompanying generated export headers from the same build
  or development package. libjson's helper API uses its own DLL import/export
  macro even where declarations remain in the legacy core `json.h` and
  `nostr-event-extra.h` headers.
- nostrdb-enabled consumers can use the now-declared cache-maintenance APIs
  `ln_ndb_invalidate_txn_cache_ext()` and `ln_ndb_force_close_txn_cache()`;
  the latter is shutdown-only and invalidates active queries on that thread.

## [0.4.0] - 2025-08-10
### Added
- NIP-47 (Nostr Wallet Connect) envelope helpers and negotiation:
  - `nostr_nwc_request_build/parse`, `nostr_nwc_response_build/parse`.
  - Encryption negotiation with `nostr_nwc_select_encryption()` (prefers `nip44-v2`, falls back to `nip04`).
  - Clear helpers: `nostr_nwc_request_body_clear`, `nostr_nwc_response_body_clear`.
- Session helpers:
  - Client: `nwc_client.h/c` (`NostrNwcClientSession`, init/clear/build_request).
  - Wallet: `nwc_wallet.h/c` (`NostrNwcWalletSession`, init/clear/build_response).
- GLib bindings for sessions and build helpers:
  - Client: `nwc_client_g.h/c`.
  - Wallet: `nwc_wallet_g.h/c`.
  - GLib functions return g_strdup-allocated JSON for allocator safety.
- Examples:
  - C: `nwc_client_example`, `nwc_wallet_example`, `nwc_error_example`.
  - GLib: `glib_client_example`, `glib_wallet_example`.
- Docs:
  - `docs/NIP47.md` covering helpers, sessions, GLib bindings, examples, and invariants.

### Changed
- Internal robustness fixes and tests across libnostr/libgo retained passing under sanitizers.

### Notes
- Public APIs follow canonical `nostr_*` naming (no thin wrappers), per project policy.

[0.4.0]: https://github.com/chebizarro/nostrc/releases/tag/v0.4.0
