# Flatpak Packaging for Grotto

This directory contains the Flatpak manifest and supporting files for building and distributing Grotto as a Flatpak application.

## Overview

Grotto is packaged as `org.nostr.Grotto` and uses the GNOME Platform runtime for GTK4 and libadwaita support.

The Flatpak is the Grotto **client and approval UI only**. The signer daemon
(`grotto-daemon`, D-Bus name `org.nostr.Signer`) holds the keys and must run on
the host from the native package (deb, RPM, Arch or Nix). Inside the sandbox it
could not identify host callers, so the Flatpak does not ship it, and a daemon
started in a sandbox refuses to serve. The host daemon recognises this UI as
the attested `flatpak:org.nostr.Grotto` approver. See the
[design note](../../../docs/designs/grotto-flatpak-caller-identity-2026-12-27.md)
and the [release gates](../packaging/flatpak/README.md).

## Prerequisites

### Install Flatpak and flatpak-builder

On Fedora/RHEL:
```bash
sudo dnf install flatpak flatpak-builder
```

On Debian/Ubuntu:
```bash
sudo apt install flatpak flatpak-builder
```

On Arch Linux:
```bash
sudo pacman -S flatpak flatpak-builder
```

### Install GNOME Runtime and SDK

```bash
flatpak remote-add --if-not-exists flathub https://dl.flathub.org/repo/flathub.flatpakrepo
flatpak install flathub org.gnome.Platform//51 org.gnome.Sdk//51
```

## Building

### Quick Build and Install (Development)

From the `flatpak/` directory:

```bash
# Build and install for the current user
flatpak-builder --user --install --force-clean build-dir org.nostr.Grotto.yaml
```

### Build Only (No Install)

```bash
flatpak-builder --force-clean build-dir org.nostr.Grotto.yaml
```

### Build with Verbose Output

```bash
flatpak-builder --verbose --force-clean build-dir org.nostr.Grotto.yaml
```

### Build a Repository for Distribution

```bash
# Build and export to a local repo
flatpak-builder --repo=repo --force-clean build-dir org.nostr.Grotto.yaml

# Create a single-file bundle
flatpak build-bundle repo org.nostr.Grotto.flatpak org.nostr.Grotto
```

## Running

After installation, run the application:

```bash
flatpak run org.nostr.Grotto
```

Or launch from your desktop environment's application menu.

## Sandbox Permissions

The Flatpak is configured with the following sandbox permissions:

| Permission | Purpose |
|------------|---------|
| `--share=ipc` | D-Bus IPC for desktop integration |
| `--socket=wayland` | Wayland display access |
| `--socket=fallback-x11` | X11 fallback for non-Wayland systems |
| `--talk-name=org.freedesktop.secrets` | GNOME Keyring/Secret Service for secure key storage |
| `--talk-name=org.nostr.Signer` | Talk to (and activate) the host signer daemon |
| `--share=network` | Network access for Nostr relay connections |
| `--talk-name=org.freedesktop.Notifications` | Desktop notifications for signing requests |
| `--talk-name=org.freedesktop.portal.Desktop` | Portal access for system integration |
| `--talk-name=org.freedesktop.portal.FileChooser` | File chooser portal for backup/restore |
| `--talk-name=org.freedesktop.portal.Background` | Background portal |

## Dependencies Built from Source

The manifest builds the dependencies the GNOME runtime lacks from the shared
modules in [`packaging/flatpak/modules/`](../../../packaging/flatpak/modules/)
(also used by the gnostr manifest): blueprint-compiler, libpeas, libsecp256k1,
libsodium, libqrencode, zbar, nsync, jansson and libwebsockets. Each module
pins a release tag and the commit that tag points to.

## Files

| File | Description |
|------|-------------|
| `org.nostr.Grotto.yaml` | The Flatpak manifest (built by the release workflow) |

## Troubleshooting

### Build Fails to Find Dependencies

Ensure the GNOME SDK is installed:
```bash
flatpak list | grep org.gnome.Sdk
```

If not listed, install it:
```bash
flatpak install flathub org.gnome.Sdk//51
```

### Application Won't Start

Check the logs:
```bash
flatpak run --verbose org.nostr.Grotto
```

### Signer Not Available

The signer daemon runs on the host. Check that the native package installed
its activation file and that the name can be activated:
```bash
ls /usr/share/dbus-1/services/org.nostr.Signer.service
busctl --user status org.nostr.Signer
```

### Keyring Access Issues

Ensure GNOME Keyring is running:
```bash
systemctl --user status gnome-keyring-daemon
```

## Development

### Testing Changes

For rapid iteration during development:

```bash
# Build incrementally (reuses cached builds)
flatpak-builder --user --install build-dir org.nostr.Grotto.yaml

# Run with debugging
flatpak run --env=G_MESSAGES_DEBUG=all org.nostr.Grotto
```

### Updating Dependencies

To update a dependency version:

1. Update the `tag` field in its module under `packaging/flatpak/modules/`
2. Update the `commit` field to the commit the tag points to (for an annotated
   tag, the peeled `^{}` line of `git ls-remote <url> 'refs/tags/<tag>*'`);
   flatpak-builder fails when they disagree
3. Rebuild with `--force-clean` to fetch the new version

### Validating the Manifest

Use `flatpak-builder` to validate the manifest syntax:

```bash
flatpak-builder --show-manifest org.nostr.Grotto.yaml
```

## Publishing to Flathub

To publish on Flathub:

1. Fork the [Flathub repository](https://github.com/flathub/flathub)
2. Create a new repository for `org.nostr.Grotto`
3. Submit the manifest with proper source URLs (replace `type: dir` with actual git repository)
4. Follow Flathub's submission guidelines

## License

The Flatpak packaging is provided under the same MIT license as Grotto.
