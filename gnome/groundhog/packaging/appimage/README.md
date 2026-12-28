# Groundhog AppImage (experimental)

The Ubuntu 24.04 recipe builds an unsigned, native-architecture AppImage
for aarch64 or x86_64. It installs the production CMake targets (not the
testing D-Bus interface), deploys dependencies with linuxdeploy and its GTK
plugin, and packages the result with appimagetool. Tool downloads are
checksummed in [tools.lock](tools.lock); a changed upstream runtime asset
fails the build until its checksum is reviewed.

## Build and smoke in the Linux CI container

Initialize the nostrdb submodule first. From the repo root, with the local
image built from `scripts/linux-ci.Dockerfile` (substitute its tag as needed):

~~~sh
docker build --provenance=false -t groundhog-appimage-ci - <<'DOCKERFILE'
FROM nostrc-linux-ci
USER root
RUN rm -f /etc/apt/sources.list.d/ddebs.list \
 && apt-get update \
 && apt-get install -y --no-install-recommends \
      fuse3 gstreamer1.0-nice gstreamer1.0-alsa gstreamer1.0-pulseaudio \
      libgstreamer-plugins-bad1.0-dev libnice-dev patchelf squashfs-tools file \
 && rm -rf /var/lib/apt/lists/*
USER ci
DOCKERFILE

mkdir -p build-audit/appimage  # must be writable by the container's ci user
docker run --rm -v "$PWD:/src:ro" -v "$PWD/build-audit/appimage:/output" \
    groundhog-appimage-ci /src/scripts/build-groundhog-appimage.sh /output

# Substitute the filename printed by the build. Use a disposable worker:
# this test needs FUSE access, not extract-and-run.
# libnice needs a non-loopback interface. An internal bridge supplies one
# without an external route.
docker network create --internal groundhog-appimage-smoke
docker run --rm --network groundhog-appimage-smoke --cap-add SYS_ADMIN --device /dev/fuse \
    -v "$PWD:/src:ro" -v "$PWD/build-audit/appimage:/output:ro" \
    groundhog-appimage-ci /src/scripts/smoke-groundhog-appimage.sh \
    /output/Groundhog-0.15.0-alpha1-aarch64.AppImage
docker network rm groundhog-appimage-smoke
~~~

The smoke starts Groundhog under Xvfb on a private D-Bus session, checks the
signer-reported role for the real sibling Grotto on the read-only mount and
denial for an unrelated same-UID client, then runs the existing bidirectional
Opus/VP8 loopback and the production media pipeline's video-establishment
fixture, using the mounted image's plugin directory and scanner.
No host GStreamer plugin discovery, external relay, device or credentials
are needed. The test does not qualify NAT/TURN, sound devices, speaker AEC,
or a host-installed desktop session.

## Launching

Run the AppImage normally for a remote signer or to use an existing native
signer. To use the bundled signer, run it with `--with-signer`. This opens
both UIs on the current session bus and starts the daemon for this launch.
Close either UI to end the bundled session. If either Grotto bus name is
already owned, quit it first or launch without the option.

A session bus that is already running does not discover activation files
by changing `XDG_DATA_DIRS` in one AppImage. The bundle therefore does not
install or overwrite D-Bus or login activation files, or try to take over
a native daemon. Grotto and its daemon are regular root-owned siblings in
`usr/bin` with no group/other write permission; the daemon pins the real
Grotto by path, device and inode. Use the mounted image for signer mode,
not extracted copies. See the [Grotto release gates](../../../../apps/grotto/packaging/appimage/README.md).

Bundled plugins cover the calling baseline, voice-note codecs and camera
capture. Speaker mode still requires both AEC factories; they are not
provided by the Ubuntu CI runtime. This recipe does not sign, upload,
auto-update, or qualify a release.
