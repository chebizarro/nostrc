# Groundhog for Arch Linux (x86_64 and aarch64)

This PKGBUILD produces only the `groundhog` package. Groundhog releases
publish `groundhog-<ver>-1-<arch>.pkg.tar.zst` for x86_64 (Arch Linux)
and aarch64 (Arch Linux ARM). Install Grotto from its own release if
you use a local signer.

Both jobs run `scripts/ci/build-arch-package.sh`, which you can run by hand
in either kind of container:

```sh
scripts/make-desktop-source-archive.sh 0.0.0-local /tmp/gh/src
docker run --rm --platform linux/arm64 -v /tmp/gh:/w -v "$PWD/scripts/ci:/ci:ro" -w /w \
  menci/archlinuxarm:base-devel sh /ci/build-arch-package.sh src/groundhog-0.0.0-local.tar.gz dist
```

Install with `pacman -U groundhog-*.pkg.tar.zst`, or let `scripts/install-groundhog.sh` download, verify and install
the newest release (see [Installing](../../../gnome/groundhog/README.md#installing)).
Run `pacman -Syu` first: the packages are built against current Arch
(Linux ARM) libraries, and a partially upgraded root (new `gtk4`, old
`glib2`) fails with `undefined symbol: g_timeout_source_new_ns`.

## Arch Linux ARM on Android (Termux proot-distro, chroot)

The aarch64 packages install and run in an Arch Linux ARM root on Android,
e.g. `proot-distro install archlinux`. No systemd services are needed for Groundhog.

- **No systemd user session, no session bus.** Start one yourself and run
  everything inside it:
  `dbus-run-session -- groundhog` (or `eval "$(dbus-launch --sh-syntax)"`
  once per shell). Groundhog reaches Grotto over that bus; the bus starts
  `grotto-daemon` on demand through its D-Bus service file, whose
  `SystemdService=` line is ignored when there is no systemd.
- **Secret Service.** Groundhog keeps its database key, and Grotto its keys,
  in a Secret Service provider. Install `gnome-keyring` and start it inside
  the same session, e.g.
  `dbus-run-session -- sh -c 'echo -n "$PASS" | gnome-keyring-daemon --unlock --components=secrets; groundhog'`.
- **Display.** Use a Termux:X11 or VNC display (`export DISPLAY=:0`), or
  Wayland where your setup provides one. Software rendering is usual:
  `GSK_RENDERER=cairo` (or `ngl` if the GPU path works) avoids blank windows
  under proot.
- **Audio and voice messages.** GStreamer plugins come from the packages'
  dependencies (`gst-plugins-base`, `gst-plugins-good`); add
  `gst-plugins-bad`/`gst-libav` for AAC. Sound needs a PulseAudio server
  reachable from the root (Termux `pulseaudio` with
  `PULSE_SERVER=127.0.0.1`). Voice and video calls use the same audio path,
  plus `gst-plugins-bad` and `libnice` (both `groundhog` dependencies) and a
  camera for video.
- **pacman sandbox.** pacman 7 downloads as a Landlock-sandboxed user, which
  proot and some kernels cannot provide. If `pacman` fails with a Landlock or
  "switching to sandbox user" error, add `DisableSandbox` under `[options]`
  in `/etc/pacman.conf`.
