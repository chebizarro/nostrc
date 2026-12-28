# Grotto Flatpak: where the signer runs and how it knows its callers

Bead: `nostrc-l1azx` (option B of `nostrc-mevv`; option A, AppImage sibling
trust, landed in `13c0aa981`). Components: NIP-55L 0.9.0 and Grotto 0.1.4, both
unreleased.

## Decision

**Hybrid: key custody stays on the host; a Grotto Flatpak is only a client and
approval UI.** The signer daemon (`grotto-daemon`, owner of `org.nostr.Signer`)
runs only as a host process from the native package. The Flatpak never owns or
activates `org.nostr.Signer`. Its approval UI reaches the host daemon through
`--talk-name=org.nostr.Signer`, and the daemon recognises it as an approver by
the existing attested `flatpak:org.nostr.Grotto` principal. A daemon that cannot
resolve bus PIDs in its own PID namespace, as inside a Flatpak, refuses to
serve instead of guessing.

This keeps fail-closed caller identification, does not weaken any sandbox and
removes a permission (`--own-name=org.nostr.Signer`) from the Flatpak, so it
does not need an owner decision. Release of a Grotto Flatpak stays blocked on
the installed-system gates in `apps/grotto/packaging/flatpak/README.md`.

## Threat model (brief)

- **Assets:** the user's Nostr secret keys, the authority to sign or decrypt
  with them, and remembered grants keyed by caller principal.
- **Adversaries in scope:** sandboxed (Flatpak) apps on the same session bus,
  and any local process that claims another app's, a website's or the approval
  UI's identity over the bus (through names or arguments).
- **Trusted:** unsandboxed same-user processes. They can already edit the grant
  file or ptrace the daemon (`signer_caller.h`), so for them the grant list
  guards against mistakes, not attacks.
- **Property to keep:** a caller principal comes only from what the bus
  attests (UID, PID, pidfd), resolved in a PID namespace where that PID names
  the same process. If that is not possible, the caller is *unidentified*:
  nothing is remembered for it and it cannot answer approvals.

## What a sandboxed daemon actually sees

Inside a Flatpak the app's bus connection goes through `xdg-dbus-proxy`.

- `GetConnectionCredentials` and `GetConnectionUnixProcessID` reach the bus
  only for names the proxy lets the app *see*. The answers are the bus
  daemon's view: host-namespace PIDs. For a sandboxed peer, including Grotto's
  own UI in the same sandbox, the PID is the **proxy process**, not the app.
- The sandbox has its own PID namespace, and its `/proc` shows only sandbox
  processes. A host PID resolves to nothing, or, if the number happens to be in
  use in the sandbox, to an **unrelated in-sandbox process**. Before this change
  nothing detected this: `identify()` read `/proc/<host pid>` as if it were
  local. With sibling trust pinning `/app/bin/grotto`, a host caller whose PID
  matched the sandboxed UI's PID would have been taken for the approval UI.
- A bus `ProcessFD` (pidfd) pins the right process, but the sandbox cannot
  turn it into an executable or a `.flatpak-info`. The kernel reports no PID
  for it in the sandbox's namespace.
- `org.freedesktop.portal.Flatpak` offers Spawn, SpawnSignal and an update
  monitor. It has no "who is this bus name" method. `xdg-desktop-portal`
  identifies *its own* callers by reading `/proc/<pid>/root/.flatpak-info` from
  the host, and offers no such service to sandboxed apps. The host-app
  Registry portal records an app id the caller claims, which is not
  attestation.
- The D-Bus `Containers1` interface, which would attach container metadata to
  credentials, is experimental, off by default and not used by Flatpak.

Activation: Flatpak exports only D-Bus service files named after the app id
(`org.nostr.Grotto*`), so the manifest's `org.nostr.Signer.service` is never
exported. A sandboxed daemon could own the name only while already running,
and while running it would squat the host signer's name.

## Options

### 1. Run the daemon outside the sandbox

- **1a. Host install (native package).** Caller identification works as it does
  today: the host reads `/proc`, and Flatpak callers are attested through the
  proxy's `.flatpak-info`. This is already the supported configuration
  (Groundhog's Flatpak talks to a native Grotto). Cost: the user installs a host
  package, so the Flatpak alone is not a complete signer.
- **1b. `flatpak-spawn --host grotto-daemon` from the Flatpak.** This needs
  `--talk-name=org.freedesktop.Flatpak`, which allows arbitrary host command
  execution: the Grotto Flatpak would no longer be sandboxed, and anything
  that compromises its network-facing UI gets host code execution. It also does
  not work as written. `/app/bin/grotto-daemon` links against the GNOME
  runtime, which the host does not have. `flatpak-spawn --host flatpak run …`
  puts it back in a sandbox, so the only working forms are a static or bundled
  host binary in a user-writable path. **Rejected:** it weakens the sandbox and
  would need the owner's approval for no gain over 1a.

### 2. Attest callers through the proxy or portal app id (daemon in the sandbox)

Not implementable, for the reasons above. No proxy, portal or bus interface
tells a sandboxed service which host process or Flatpak app is behind a bus
name, and every sandboxed peer arrives as the proxy. The sandboxed daemon can
identify only processes inside its own sandbox, and only over a private
channel, for example a Unix socket whose `SO_PEERCRED` PID is local. Host
apps such as Groundhog, browsers and the CLI would all be unidentified. That
is a signer that only its own UI can use, so not a signer. **Rejected.**

### 3. Hybrid: host daemon, Flatpak UI (chosen)

The daemon runs only on the host (1a). The Flatpak ships the UI and talks to
the host daemon. The host attests the UI as `flatpak:org.nostr.Grotto`
(`NIP55L_APPROVAL_UI_FLATPAK_ID`), which a sandboxed app cannot forge: the
`.flatpak-info` comes from Flatpak, sits read-only in the proxy's root, and a
nested sandbox's connections go through the caller's own proxy. A daemon that
finds itself unable to resolve bus PIDs refuses to export, so a mispackaged
Flatpak cannot squat `org.nostr.Signer` or misidentify callers.

Residual risks, accepted under the model:

- Flatpak app ids are not bound to a remote. A user who installs another
  remote's `org.nostr.Grotto` gives that app approver rights. Installing needs
  the user or a trusted same-user process. Pinning the `[Instance] origin`
  would be optional future hardening.
- Any Flatpak granted `--own-name=org.nostr.Signer` at install time can race
  the host daemon for the name. This is activation gate 4 and is unchanged
  here.
- The Flatpak UI is not a *manager* (`signer_caller_is_manager` admits only
  installed host executables). Settings-host management through Control1 needs
  the native UI or Settings panel.

## Implementation (this bead)

1. `signer_caller_bus_pids_local()` (nip55l): the bus must report the daemon's
   own unique name as `getpid()`. This fails behind a proxy, in a Flatpak or in
   another PID namespace. `signer_export()` refuses to serve when it fails, and
   both daemons exit non-zero. `identify()` also leaves every caller
   unidentified on such a bus (defence in depth). Linux only. macOS buses
   attest no PIDs and keep the existing `unattested` model.
2. When the bus supplies a pidfd, the PID it names in the daemon's namespace
   (`/proc/self/fdinfo`, `Pid:`) must equal the attested PID, or the caller is
   unidentified. The same check applies to NIP-5F peers. This closes the
   remaining case where a foreign-namespace PID coincides with a local one.
3. Flatpak manifest (`apps/grotto/flatpak/org.nostr.Grotto.yaml`, the one the
   release workflow builds): drop `--own-name=org.nostr.Signer` and the
   unexported `org.nostr.Signer.service`, and add
   `--talk-name=org.nostr.Signer`.
4. Stale copies: `apps/grotto/packaging/flatpak/org.nostr.Grotto.yml` and
   `apps/grotto/flatpak/org.nostr.Grotto.json` duplicated the manifest with
   wrong pins (secp256k1 `…c7d4`, libsodium `d72e3f0`, libwebsockets
   `b0a749c`, none of which match their tags), meson for jansson (which has no
   meson build), a nonexistent flatcc repository (`dvidelern`) and GNOME 47.
   They are removed. The canonical manifest uses the shared
   `packaging/flatpak/modules/`, whose pins were checked against upstream with
   `git ls-remote` on 2026-12-27:

   | Module | Tag | Commit (peeled) |
   |---|---|---|
   | secp256k1 | v0.5.1 | 642c885b6102725e25623738529895a95addc4f4 |
   | libsodium | 1.0.20-RELEASE | 9511c982fb1d046470a8b42aa36556cdb7da15de |
   | libwebsockets | v4.3.3 | 4415e84c095857629863804e941b9e1c2e9347ef |
   | jansson (cmake-ninja) | v2.14 | 684e18c927e89615c2d501737e90018f4930d6c5 |
   | nsync | 1.29.2 | 7cf7a68ca123f7563e05b1657a7e73b43c885971 |

Still open: the installed-system acceptance for gates 2 to 5 in the Flatpak
README (approver on an installed host and Flatpak pair, secret custody,
activation ownership, browser host) and a real `flatpak-builder` run.
