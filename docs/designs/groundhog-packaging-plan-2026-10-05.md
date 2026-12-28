# Groundhog alpha packaging plan (W30)

**Owner decision (2026-10-05):** ship the alpha as Flatpak, AppImage, Debian/Ubuntu
`.deb`, Fedora RPM, Arch and Nix packages ("etc."). The signer is renamed
**Grotto** (`org.nostr.Grotto`, W31, nostrc-8otj) and gets its own UX pass
before it is promoted. Groundhog needs a signer for account actions, but
Grotto is needed only for Grotto-backed accounts; NIP-46 remote accounts use
a phone or bunker instead. Tracking: nostrc-xxv6, nostrc-3g36a.

## Where we start

Groundhog today has CMake install rules (binary, desktop file, D-Bus service,
metainfo, GSettings schema, one 512px icon) and nothing else: it is absent from
every packaging recipe in the tree.

| Asset in the tree | Covers | Reusable for Groundhog |
|---|---|---|
| `apps/gnostr-signer/packaging/flatpak/org.gnostr.Signer.yml` (GNOME 47 runtime; modules libsecp256k1, libsodium, nsync, jansson, flatcc, libwebsockets) | signer | module list is the common base |
| `.github/workflows/gnostr-appimage.yml` (linuxdeploy + GTK plugin, Ubuntu 24.04) | gnostr | recipe shape |
| `debian/` unified source package (`BUILD_APPS=OFF`, headless stack) | libnostr, login stack, relayd | add binary packages |
| `packaging/rpm/nostr-login.spec` | headless stack | subpackages; nsync still unresolved on Fedora (nostrc-dd5y) |
| `packaging/archlinux/PKGBUILD` (`gnostr`, `gnostr-signer`) | gnostr, signer | split package |
| `flake.nix` (signer daemon only) | signer daemon | add outputs |
| `snap/*/snapcraft.yaml` | gnostr, signer, daemon | optional |
| `.github/workflows/release.yml` (component tags `<name>-v<version>`) | gnostr, signer | add a `groundhog` component |

Runtime requirements that constrain the targets: GTK >= 4.14, libadwaita >= 1.5,
libsoup 3, json-glib, libsecret, libsodium, sqlcipher, GStreamer >= 1.20 (voice;
Opus/Ogg plus AAC/MP4 decode from "bad"/libav), libxml2 (W29 link previews), and
the in-tree libraries (libnostr, nostr-gobject, libmarmot, nostrdb, nsync).
That means Ubuntu 24.04+, Debian 13+, Fedora 40+, current Arch and nixpkgs
unstable/24.11+.

## Sequencing

1. **Rename first (W31), package second.** Publishing `gnostr-signer` packages
   and renaming them a week later means transitional packages, Flatpak
   end-of-life redirects and AUR renames. The mechanical rename is days of
   work; package names are forever. Recipes below already use `grotto`.
2. **Groundhog-only groundwork can proceed now** (it does not depend on the
   signer's name): install-rule audit, icons at all hicolor sizes, metainfo to
   Flathub quality, release-workflow component, version tag.
3. Then the targets, in the order that gives users something soonest:
   Flatpak, AppImage, `.deb`, RPM, Arch, Nix.

## Groundwork (target-independent)

- **G1 install audit.** `cmake --install` into a staging prefix with
  `BUILD_TESTING=OFF` (a testing build refuses to install: it carries the
  test-only D-Bus interface) and compare against the hicolor/AppStream/desktop
  specs: scalable + symbolic app icon, 48/64/128/256px rasters, autostart file,
  `gschemas`, translations (none yet), licence file.
- **G2 metainfo.** `appstreamcli validate --strict` and Flathub's linter:
  screenshots (hosted, light and dark), `<content_rating>`, `<branding>`,
  `<launchable>`, release entry for 0.12.0 with a date, developer id
  (`org.nostr`), URLs. Screenshots come from the GUI tests' screenshot hooks.
- **G3 signer coupling.** Grotto is optional for Groundhog packages: users
  with a Grotto-backed account install it separately, while remote-signer-only
  accounts do not need it. The Flatpak still talks to a natively installed
  Grotto for local accounts; no Grotto Flatpak is claimed. Groundhog's
  onboarding offers both local and remote signers.
- **G4 release mechanics.** `groundhog-v0.12.0` tag; `release.yml` gains a
  `groundhog` component with one job per target, each uploading an artifact
  and running an install-and-launch smoke test (`groundhog --smoke`, which
  exists for exactly this) on a clean image.
- **G5 reproducible inputs.** Submodules (`third_party/nostrdb`, `nsync`) must
  be in the source archive `release.yml` builds, or vendored for Flatpak.

## Targets

> AppImage update (nostrc-h3kh): the [experimental Groundhog recipe](../../gnome/groundhog/packaging/appimage/README.md)
> uses same-mount sibling trust (nostrc-mevv). Its opt-in bundled signer mode
> starts Grotto and the daemon for that launch instead of registering native
> D-Bus services. The older blocker and activation plan below are historical;
> release acceptance remains separate.

### Flatpak (primary)
- Manifest `gnome/groundhog/packaging/flatpak/org.nostr.Groundhog.yml`,
  GNOME 47 runtime (48 when it ships libadwaita we need nothing newer from).
  Modules: libsecp256k1, libsodium, sqlcipher, nsync, jansson, libwebsockets,
  libqrencode (shared library for the pairing QR), then the monorepo with
  `-DBUILD_GROUNDHOG=ON -DBUILD_TESTING=OFF`.
- Permissions: wayland + fallback-x11, ipc, network, pulseaudio (voice),
  `--talk-name=org.freedesktop.secrets`, `--talk-name=org.nostr.Signer`,
  notifications and the file-chooser/background portals. No home access:
  attachments go through the portal.
- Signer: a **native Grotto** owns `org.nostr.Signer` for Grotto-backed
  accounts; remote accounts use signer relays and do not need Grotto.
  Bundling a signer inside Groundhog's sandbox would give two key stores.
- Distribution: our own Flatpak remote first (GitHub Pages + `flat-manager`
  or a static OSTree repo from CI), Flathub submission once G2 passes and
  Grotto's UX pass is done. Flathub wants a tagged release and no network at
  build time.
- Test: `flatpak-builder --install` in the Ubuntu 24.04 VM and Fedora container,
  `flatpak run org.nostr.Groundhog --smoke`.

### AppImage
- Same recipe shape as `gnostr-appimage.yml`: install to `AppDir/usr`,
  `linuxdeploy` with the GTK plugin, bundle GStreamer plugins and the
  GSettings schema. Built on Ubuntu 24.04 for x86_64 and aarch64.
- Signer: bundle `grotto` and `grotto-daemon` in the same AppImage and start
  the daemon on demand (the AppImage's `AppRun` exports a private
  `XDG_DATA_DIRS` entry with the D-Bus service file), since an AppImage user
  has no package manager to pull a dependency.
- No auto-update in the alpha; `zsync` metadata later.

### Debian / Ubuntu
- Add binary packages `groundhog` and `grotto` (+ `grotto-daemon`) to the
  unified `debian/` source package; the build currently passes
  `BUILD_APPS=OFF`/`BUILD_NOSTR_GOBJECT=OFF`, so the GUI stack needs its own
  configure pass or the flags flipped with the extra Build-Depends
  (libgtk-4-dev, libadwaita-1-dev, libsoup-3.0-dev, libsecret-1-dev,
  libsqlcipher-dev, libgstreamer1.0-dev, blueprint-compiler, libxml2-dev).
- `groundhog` Suggests `grotto` for local accounts; remote-only users can
  omit it. Build-Depends on `libqrencode-dev` and Depends on `libqrencode4`
  for the pairing QR; Recommends the GStreamer plugin packages.
- Distribution: an apt repository (signed, GitHub Pages or Cloudsmith) for
  Ubuntu 24.04/24.10 and Debian 13; a PPA is optional.
- Test: `dpkg-buildpackage` in clean Docker images, `lintian`, install +
  `groundhog --smoke` under Xvfb.

### Fedora RPM
- Subpackages `groundhog` and `grotto` in a GUI spec beside
  `nostr-login.spec` (or the same spec with a `%bcond gui`).
- Blocked on nsync for Fedora (nostrc-dd5y): vendor `third_party/nsync` as a
  bundled static library for the RPM build, declared with
  `Provides: bundled(nsync)`.
- Distribution: COPR for Fedora 40/41/42.

### Arch
- Extend the split PKGBUILD: `groundhog`, `grotto` (replaces/provides
  `gnostr-signer`). Publish `groundhog-git` and a tagged `groundhog` to the
  AUR.

### Nix
- `flake.nix` gains `packages.groundhog` and `packages.grotto` (wrapGAppsHook4,
  GStreamer plugin path), plus a NixOS module is out of scope for the alpha.

### Not in the alpha
- macOS `.dmg` (needs notarization and the Keychain path hardened:
  nostrc-2hmd) and Windows. Snap only if someone asks.

## What building it showed (2026-10-05)

Built and installed on Ubuntu 24.04 x86_64 (the `gnome-dev` VM). These
findings replace the assumptions in the target sections above where they
differ.

- **An app-only install was incomplete.** Groundhog, `grotto` and
  `grotto-daemon` load `libnostr-json.so.1` at run time; every other in-tree
  library is static. `cmake --install <build>/gnome/groundhog` left it behind.
  Fixed: each app installs a private copy in `<libdir>/<app>/` with a
  relative RUNPATH (`cmake/NostrcPrivateJsonLib.cmake`).
- **Debian: a separate recipe, not more packages in `debian/`.** The
  top-level recipe configures the headless flavour (`NOSTR_WITH_GLIB=OFF`,
  shared libraries); the desktop apps need the GLib flavour, linked
  statically. `packaging/debian-desktop/` builds `groundhog-messenger`
  (named `groundhog` up to 0.14.0-alpha1; nostrc-fi7v8) and `grotto`
  (app + background service in one package) through
  `scripts/build-desktop-deb.sh`. Installed and exercised: all three bus names
  are activatable, a call to `org.nostr.Signer` starts `grotto-daemon`,
  `groundhog --smoke` passes.
- **Flatpak: GNOME 51, not 47.** Flathub now carries runtimes 49, 50 and 51;
  47 is past end of life. 51 has the GTK 4.24 / libadwaita 1.10 Groundhog is
  developed against. The SDK has no `tclsh` (sqlcipher needs it to build), and
  nsync, jansson and libwebsockets need small flags to configure with its
  CMake and compiler. The older Grotto manifest pinned commits that do not
  match their tags and was never built.
- **Grotto cannot live in a sandbox or a moving mount yet
  (nostrc-mevv).** The daemon identifies callers through `/proc` and trusts
  its approval UI by absolute path and inode. Inside a Flatpak it cannot
  resolve host PIDs, and Flatpak will not export a service file for
  `org.nostr.Signer` from an app called `org.nostr.Grotto`; inside an AppImage
  the mount path changes on every run. So for the alpha: **Groundhog's
  Flatpak talks to a natively installed Grotto for Grotto-backed accounts**;
  remote-only accounts do not need Grotto. There is **no Grotto Flatpak**,
  and the **AppImage waits** for that design.
- **Historical first-run blocker (nostrc-sh5h), superseded by G08.** The
  daemon now summons the windowless approver and it subscribes before catch-up.
  Source/private-bus proof is not installed stock-GNOME acceptance: that remains
  open in nostrc-u6v55.9.1 and the G12 manual matrix.
- **One deb per release.** A deb built on Ubuntu 24.04 does not install on
  26.04 or Debian 13: secp256k1's library package is `libsecp256k1-1`,
  `-6` and `-2` respectively. The release builds a deb for each (version
  suffix `~ubuntu24.04`, `~ubuntu26.04`, `~debian13`); an apt repository
  will need a suite per release.
- **Package metadata contact.** Debian, RPM and AUR recipes carry the
  maintainer the owner chose: Biz <chebizarro@protonmail.com>.

## NIP-46 packaging and user-facing notes (2026-10-07)

The QR pairing flow requires libqrencode at build and runtime: the Flatpak
bundles a shared library, Debian/Ubuntu uses `libqrencode-dev`/`libqrencode4`,
Fedora uses `pkgconfig(libqrencode)`/`qrencode-libs`, Arch uses `qrencode`,
and the Nix derivation includes `qrencode`. The Linux gate image and both
Groundhog CI jobs install `libqrencode-dev`.

Package descriptions must distinguish Grotto-backed accounts from remote
signers. A remote-only user can skip Grotto, including with the Groundhog
Flatpak. Signer relays see connection timing, IP address unless Tor is used,
and the client-to-signer transport-key link. A remote account requires a
working encrypted SQLCipher store; memory-only mode is unavailable. Cached
messages remain readable when a phone is offline, but new decryptions and
signing wait for the signer. Before rolling back to an alpha without NIP-46
support, select a Grotto account or read-only mode; a remote-only selection
cannot be used by the older binary.

## Grotto G12 reconciliation (2026-10-14)

Grotto is **Preview 0.1.0**, independently versioned, unreleased. One `grotto`
deb contains GUI + daemon and recommends `gnome-shell-extension-nostr`. Native
recipes must satisfy GTK ≥4.14, libadwaita ≥1.5 and GLib ≥2.80; historical RHEL 9 /
Fedora 38 targets cannot be inferred compatible. Debian stable/Fedora installed
acceptance is still open. Required camera dependencies are zbar, libqrencode and
GStreamer core/video/appsink + base/good runtime capture plugins. The dedicated
CI and shared local image/package checker enforce those dependencies.

Component recipe: `apps/grotto/packaging/debian`; desktop bundle recipe remains
`packaging/debian-desktop` (same single Grotto package). RPM and standalone Arch
recipes now use canonical CMake component installs and a complete local source
archive, not fictitious tags or the AppImage desktop file. Nix has one 0.1.0
GUI+daemon output with the actual wrapped executable attested; its old daemon
output aliases it. Each recipe still needs its own native install acceptance.
Canonical assets include desktop file, both activation services, metainfo,
painted/symbolic icons, schema, Control1 XML, opt-in autostart template, native
user unit and explicit bunker/headless network drop-ins. The base unit remains
localhost-only; no SIGHUP reload, no automatic remote or login enablement.

**Sandbox gate outcome: NOT ACCEPTED.** Grotto Flatpak/AppImage remain experimental,
not release-supported, until all five gates pass with positive and negative
installed-system evidence: host caller attestation, trusted approver identification,
Secret-portal custody, activation ownership and browser-host behavior. Do not relax
path/device/inode checks. Existing manifests are not proof. AppImage bundling
`nostrc-h3kh` stays deferred; Snap only on demand. A Groundhog Flatpak using a
native signer is a different distribution path, not acceptance of a sandboxed signer.

AppStream says **Grotto (Preview)**, signing is not publication, same-user malware
is outside the boundary, and explicit key-management UI can transiently handle
keys. Screenshots under `apps/grotto/data/screenshots` are real UI templates with
disposable fixture data from `signer/ui-layout`, not installed-session evidence.
The [manual acceptance handoff](../testing/grotto-manual-acceptance.md) covers all
three Ubuntu sessions, camera, systemd, Shell 46/50 and a11y, with open bead owners.
See [release readiness](../reviews/grotto-release-readiness-2026-10-14.md).
Removing Preview requires a separate owner decision after all promotion gates.

## Risks

- **The signer is the product's front door and is not ready.** Mitigation:
  rename now, ship it as "Grotto (preview)" alongside Groundhog, and gate
  Flathub submission on its UX pass.
- **Voice codecs.** AAC/MP4 decode from White Noise needs GStreamer "bad" or
  libav; Flatpak's runtime has `org.freedesktop.Platform.ffmpeg-full`, Fedora
  ships without patented codecs. Groundhog already degrades honestly when a
  plugin is missing; the package descriptions must say what to install.
- **No CI minutes are spent on packaging yet.** Each target adds a job; keep
  them on tags and manual dispatch, not on every push.
