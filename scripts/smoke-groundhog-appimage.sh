#!/usr/bin/env bash
# Run inside a disposable Linux CI container with an isolated bridge and FUSE.
set -euo pipefail
[[ $# == 1 ]] || { echo "Usage: $0 Groundhog-*.AppImage" >&2; exit 2; }
root=$(cd "$(dirname "$0")/.." && pwd)
image=$(realpath "$1")
test -x "$image"
tmp=$(mktemp -d)
trap 'rm -rf -- "$tmp"' EXIT

cmake -S "$root/gnome/groundhog/tests/media/calls" -B "$tmp/calls" -G Ninja \
    -DGROUNDHOG_ENABLE_CALLS=ON -DGROUNDHOG_REQUIRE_CALLS=ON
cmake --build "$tmp/calls" --parallel "${JOBS:-4}" \
    --target test-groundhog-call-loopback test-groundhog-call-media

export HOME="$tmp/home" XDG_RUNTIME_DIR="$tmp/run" XDG_DATA_HOME="$tmp/data" \
    XDG_CACHE_HOME="$tmp/cache" XDG_CONFIG_HOME="$tmp/config" XDG_STATE_HOME="$tmp/state"
mkdir -m700 "$HOME" "$XDG_RUNTIME_DIR"
unset DBUS_SESSION_BUS_ADDRESS APPIMAGE_EXTRACT_AND_RUN
export GSETTINGS_BACKEND=memory GROUNDHOG_CALL_TEST_REQUIRE_RUNTIME=1
export GST_REGISTRY_1_0="$tmp/registry.bin"
dbus-run-session -- xvfb-run -a /usr/bin/python3 -I \
    "$root/gnome/groundhog/packaging/appimage/smoke.py" \
    "$image" "$tmp/calls"
