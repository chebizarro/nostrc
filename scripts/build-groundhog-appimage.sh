#!/usr/bin/env bash
# Build an unsigned Groundhog AppImage on Ubuntu 24.04 (see recipe README).
set -euo pipefail
root=$(cd "$(dirname "$0")/.." && pwd)
recipe="$root/gnome/groundhog/packaging/appimage"
[[ $# == 1 && "$1" == /* ]] || { echo "Usage: $0 /absolute/output-directory" >&2; exit 2; }
out=$1
arch=$(uname -m)
[[ "$(uname -s)" == Linux && "$arch" =~ ^(aarch64|x86_64)$ ]] || {
    echo "Build on aarch64 or x86_64 Linux" >&2; exit 2;
}
mkdir -p "$out"
work=$(mktemp -d "$out/.groundhog-appimage.XXXXXXXX")
trap 'rm -rf -- "$work"' EXIT
appdir="$work/AppDir"
tools="$work/tools"
build="$out/cmake"
mkdir -p "$tools" "$appdir/usr"

# Same linuxdeploy release as the gnostr AppImage recipe. The GTK plugin is
# pinned separately. appimagetool embeds the supplied native type-2 runtime.
download() {
    local url=$1 file=$2 sha=$3
    curl --fail --location --connect-timeout 15 --max-time 120 "$url" -o "$file"
    printf '%s  %s\n' "$sha" "$file" | sha256sum --check --status
    chmod +x "$file"
}
while read -r sha url; do
    download "$url" "$tools/${url##*/}" "$sha"
done < <(sed -n "/^$arch /s/^$arch //p; /^all /s/^all //p" "$recipe/tools.lock")
export APPIMAGE_EXTRACT_AND_RUN=1

cmake -S "$root" -B "$build" -G Ninja -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_INSTALL_PREFIX=/usr -DCMAKE_INSTALL_LIBDIR=lib \
    -DBUILD_TESTING=OFF -DBUILD_GROUNDHOG=ON -DBUILD_NOSTR_GOBJECT=ON \
    -DBUILD_NOSTR_GTK=ON -DBUILD_APPS=ON -DBUILD_GNOSTR_APP=OFF -DBUILD_NATIVE_HOST=OFF \
    -DBUILD_RELAYD=OFF -DBUILD_FIPS=OFF -DSIGNET_ENABLE=OFF \
    -DNIP55L_SECRET_BACKEND=libsecret -DGROUNDHOG_STORE_KEY_DEFAULT_BACKEND=secret-service \
    -DNIP55L_APPROVAL_UI_PATHS= -DNIP55L_APPROVAL_UI_SIBLING=grotto \
    -DGROUNDHOG_ENABLE_CALLS=ON -DGROUNDHOG_REQUIRE_CALLS=ON
cmake --build "$build" --parallel "${JOBS:-4}" --target groundhog grotto grotto-daemon
DESTDIR="$appdir" cmake --install "$build/gnome/groundhog"
DESTDIR="$appdir" cmake --install "$build/apps/grotto"

share="$appdir/usr/share"
lib="$appdir/usr/lib"
bin="$appdir/usr/bin"
# Never ship native activation units or expose absolute /usr/bin Exec paths.
rm -rf "$share/dbus-1/services" "$share/systemd" "$appdir/usr/include" "$lib/cmake" "$lib/pkgconfig"
rm -f "$share/applications/org.nostr.Grotto.desktop"
desktop="$share/applications/org.nostr.Groundhog.desktop"
sed -i 's/^DBusActivatable=true$/DBusActivatable=false/' "$desktop"
install -Dm644 "$root/LICENSE" "$share/doc/groundhog/copyright"

gst=$(pkg-config --variable=pluginsdir gstreamer-1.0)
scanner="$(pkg-config --variable=pluginscannerdir gstreamer-1.0)/gst-plugin-scanner"
install -Dm755 "$scanner" "$appdir/usr/libexec/gst-plugin-scanner"
plugins=()
while read -r name; do
    install -Dm755 "$gst/libgst$name.so" "$lib/gstreamer-1.0/libgst$name.so"
    plugins+=(--library "$lib/gstreamer-1.0/libgst$name.so")
done < <(sed '/^#/d; /^$/d' "$recipe/gstreamer-plugins")
gio="$(pkg-config --variable=giomoduledir gio-2.0)/libgiognutls.so"
install -Dm755 "$gio" "$lib/gio/modules/libgiognutls.so"

export LD_LIBRARY_PATH="$lib:$lib/groundhog:$lib/grotto"
DEPLOY_GTK_VERSION=4 "$tools/linuxdeploy-$arch.AppImage" --appdir "$appdir" \
    --desktop-file "$desktop" \
    --executable "$bin/groundhog" --executable "$bin/grotto" \
    --executable "$bin/grotto-daemon" \
    --library "$appdir/usr/libexec/gst-plugin-scanner" \
    --library "$lib/gio/modules/libgiognutls.so" \
    "${plugins[@]}" --plugin gtk
unset LD_LIBRARY_PATH

# Regenerate caches after linuxdeploy-gtk has added system schemas.
glib-compile-schemas --strict "$share/glib-2.0/schemas"
gio-querymodules "$lib/gio/modules"
rm -f "$appdir/AppRun"
install -m755 "$recipe/AppRun" "$appdir/AppRun"
chmod -R go-w "$appdir"
for exe in grotto grotto-daemon; do
    [[ -f "$bin/$exe" && ! -L "$bin/$exe" ]]
done

version=$("$appdir/AppRun" --version)
version=${version#Groundhog }
[[ "$version" =~ ^[0-9]+\.[0-9]+\.[0-9]+(-[a-zA-Z0-9.-]+)?$ ]]
name="Groundhog-$version-$arch.AppImage"
ARCH="$arch" "$tools/appimagetool-$arch.AppImage" --no-appstream \
    --runtime-file "$tools/runtime-$arch" "$appdir" "$work/$name"
mv "$work/$name" "$out/$name"
printf 'Built %s/%s\n' "$out" "$name"
