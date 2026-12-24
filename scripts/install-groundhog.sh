#!/bin/sh
# Install the latest Groundhog release with Grotto (its signer) and
# grotto-panels from GitHub, using the system package manager.
#
#   curl -fsSL https://raw.githubusercontent.com/chebizarro/nostrc/master/scripts/install-groundhog.sh | sh
#   sh install-groundhog.sh --version 0.13.1-alpha1 --yes
#
# Every Groundhog release is a pre-release and other components publish in the
# same repository, so GitHub's "latest release" does not apply: this takes the
# newest groundhog-v* release. Packages are chosen from that release's
# SHA256SUMS and each download must match it before anything is installed.
#
# Native packages: Ubuntu 24.04 and 26.04 and Debian 13 (.deb), Fedora (.rpm,
# built on Fedora 42), Arch Linux (.pkg.tar.zst); x86_64 and aarch64.
# Elsewhere, or with --flatpak, the Groundhog Flatpak bundle (without Grotto).
set -eu

REPO=${GROUNDHOG_REPO:-chebizarro/nostrc}
TAG_PREFIX=groundhog-v

usage() {
	cat <<'USAGE'
Usage: install-groundhog.sh [options]

Install Groundhog, Grotto and grotto-panels from the newest Groundhog release.

Options:
  --version VERSION  install this release (e.g. 0.13.1-alpha1 or groundhog-v0.13.1-alpha1)
  --flatpak          install the Groundhog Flatpak bundle instead (no Grotto)
  --distro NAME      skip detection: ubuntu24.04, ubuntu26.04, debian13, fedora or arch
  -y, --yes          do not ask for confirmation (required when no terminal is attached)
  -n, --dry-run      show the release and packages, but download and install nothing
  -h, --help         show this help

Environment:
  GITHUB_TOKEN       optional token for GitHub API requests (higher rate limit)
  GROUNDHOG_REPO     owner/repo to install from (default chebizarro/nostrc)
USAGE
}

say() { printf '%s\n' "$*"; }
warn() { printf 'install-groundhog: %s\n' "$*" >&2; }
die() {
	warn "$*"
	exit 1
}
have() { command -v "$1" >/dev/null 2>&1; }

version=
use_flatpak=0
distro=
assume_yes=0
dry_run=0
while [ $# -gt 0 ]; do
	case $1 in
	--version)
		[ $# -ge 2 ] || die "--version needs a value"
		version=$2
		shift 2
		;;
	--version=*)
		version=${1#*=}
		shift
		;;
	--flatpak)
		use_flatpak=1
		shift
		;;
	--distro)
		[ $# -ge 2 ] || die "--distro needs a value"
		distro=$2
		shift 2
		;;
	--distro=*)
		distro=${1#*=}
		shift
		;;
	-y | --yes)
		assume_yes=1
		shift
		;;
	-n | --dry-run)
		dry_run=1
		shift
		;;
	-h | --help)
		usage
		exit 0
		;;
	*) die "unknown option: $1 (see --help)" ;;
	esac
done

[ "$(uname -s)" = Linux ] || die "Groundhog packages are for Linux; this is $(uname -s)"

# --- downloads ---------------------------------------------------------------

if have curl; then
	fetch() { # fetch URL [OUTPUT]
		if [ -n "${GITHUB_TOKEN:-}" ] && [ "${1#https://api.github.com/}" != "$1" ]; then
			curl -fsSL --retry 3 -H "Authorization: Bearer $GITHUB_TOKEN" -o "${2:--}" "$1"
		else
			curl -fsSL --retry 3 -o "${2:--}" "$1"
		fi
	}
elif have wget; then
	fetch() {
		if [ -n "${GITHUB_TOKEN:-}" ] && [ "${1#https://api.github.com/}" != "$1" ]; then
			wget -q --tries=3 --header="Authorization: Bearer $GITHUB_TOKEN" -O "${2:--}" "$1"
		else
			wget -q --tries=3 -O "${2:--}" "$1"
		fi
	}
else
	die "needs curl or wget"
fi

if have sha256sum; then
	sha256() { sha256sum "$1" | cut -d' ' -f1; }
elif have shasum; then
	sha256() { shasum -a 256 "$1" | cut -d' ' -f1; }
else
	die "needs sha256sum (coreutils) or shasum"
fi

# --- release -------------------------------------------------------------------

if [ -n "$version" ]; then
	case $version in
	"$TAG_PREFIX"*) tag=$version ;;
	v*) tag=$TAG_PREFIX${version#v} ;;
	*) tag=$TAG_PREFIX$version ;;
	esac
else
	# Releases come newest first; drafts are not listed without access.
	releases=$(fetch "https://api.github.com/repos/$REPO/releases?per_page=100") ||
		die "could not list releases of $REPO (set GITHUB_TOKEN if rate-limited)"
	tag=$(printf '%s\n' "$releases" | sed -n 's/^ *"tag_name": *"\([^"]*\)".*/\1/p' |
		grep "^$TAG_PREFIX" | head -n 1) || true
	[ -n "$tag" ] || die "no $TAG_PREFIX* release found in $REPO"
fi
base="https://github.com/$REPO/releases/download/$tag"

work=$(mktemp -d "${TMPDIR:-/tmp}/install-groundhog.XXXXXX")
trap 'rm -rf "$work"' EXIT INT TERM
chmod 755 "$work" # apt's sandbox user must be able to read local .debs
fetch "$base/SHA256SUMS" "$work/SHA256SUMS" || die "release $tag not found (no SHA256SUMS)"

# --- platform ------------------------------------------------------------------

case $(uname -m) in
x86_64 | amd64) deb_arch=amd64 rpm_arch=x86_64 ;;
aarch64 | arm64) deb_arch=arm64 rpm_arch=aarch64 ;;
*) die "unsupported architecture $(uname -m): packages are built for x86_64 and aarch64" ;;
esac

if [ "$use_flatpak" = 0 ] && [ -z "$distro" ]; then
	ID='' ID_LIKE='' VERSION_ID='' VERSION_CODENAME='' UBUNTU_CODENAME=''
	# shellcheck disable=SC1091
	[ -r /etc/os-release ] && . /etc/os-release
	case " $ID $ID_LIKE " in
	*" arch "*) distro=arch ;;
	*" fedora "*) distro=fedora ;;
	*" ubuntu "* | *" debian "*)
		# Ubuntu derivatives carry UBUNTU_CODENAME; Debian derivatives
		# (Raspberry Pi OS, ...) share Debian's VERSION_CODENAME.
		case ${UBUNTU_CODENAME:-}:$ID:$VERSION_ID:${VERSION_CODENAME:-} in
		noble:* | :ubuntu:24.04:*) distro=ubuntu24.04 ;;
		resolute:* | :ubuntu:26.04:*) distro=ubuntu26.04 ;;
		:*:*:trixie | :debian:13:*) distro=debian13 ;;
		esac
		;;
	esac
	if [ -z "$distro" ]; then
		if have flatpak; then
			warn "no native Groundhog packages for ${ID:-this system} ${VERSION_ID:-}; using the Flatpak (Groundhog only, no Grotto)"
			use_flatpak=1
		else
			die "no native packages for ${ID:-this system} ${VERSION_ID:-}: install flatpak and rerun, or force one with --distro"
		fi
	fi
fi

# Asset names come from SHA256SUMS ("<sha256>  <name>"). Debian versions use
# "~" (0.13.1~alpha1-1~debian13), which GitHub turns into "." in uploaded asset
# names. Releases since 0.13.1-alpha1 list the "." names; that release lists
# "~": match either, download by the asset name, verify by the listed name.
names=$(sed -n 's/^[0-9a-f]\{64\}  *\*\{0,1\}\(.*\)$/\1/p' "$work/SHA256SUMS")
pick() { printf '%s\n' "$names" | grep -E "$1" || true; }

if [ "$use_flatpak" = 1 ]; then
	have flatpak || die "flatpak is not installed"
	kind=flatpak
	files=$(pick "^org\.nostr\.Groundhog-.*-$rpm_arch\.flatpak\$")
	want=1
else
	want=3
	case $distro in
	ubuntu24.04 | ubuntu26.04 | debian13)
		kind=deb
		# The package was named groundhog up to 0.14.0-alpha1.
		files=$(pick "^(libgrotto-panels-0-0|grotto|groundhog|groundhog-messenger)_[^_]+[.~]${distro}_${deb_arch}\.deb\$")
		# Keep an installed -dev package in lockstep with its runtime.
		if [ "$(dpkg-query -W -f='${db:Status-Status}' libgrotto-panels-0-dev 2>/dev/null)" = installed ]; then
			runtime=$(printf '%s\n' "$files" | grep '^libgrotto-panels-0-0_' || true)
			dev=libgrotto-panels-0-dev_${runtime#libgrotto-panels-0-0_}
			printf '%s\n' "$names" | grep -Fxq -- "$dev" ||
				die "release $tag is missing the matching $dev; refusing to remove the installed development package"
			files=$(printf '%s\n' "$files" "$dev")
			want=4
		fi
		;;
	fedora)
		kind=rpm
		files=$(pick "^(grotto-panels|grotto|groundhog)-[0-9][^-]*-[^-]+\.fc[0-9]+\.${rpm_arch}\.rpm\$")
		;;
	arch)
		kind=arch
		files=$(pick "^(grotto-panels|grotto|groundhog)-[0-9][^-]*-[0-9]+-${rpm_arch}\.pkg\.tar\.zst\$")
		;;
	*) die "unknown --distro $distro (ubuntu24.04, ubuntu26.04, debian13, fedora or arch)" ;;
	esac
fi
count=$(printf '%s\n' "$files" | grep -c . || true)
[ "$count" = "$want" ] || die "release $tag has $count matching package(s) for ${distro:-flatpak} $rpm_arch, expected $want"

say "Release: $tag (https://github.com/$REPO/releases/tag/$tag)"
say "Target:  ${distro:-flatpak} $rpm_arch"
say "Packages:"
printf '%s\n' "$files" | tr '~' '.' | sed 's/^/  /'
if [ "$dry_run" = 1 ]; then
	say "Dry run: nothing downloaded or installed."
	exit 0
fi

# A hold on the old package name (the workaround for apt replacing it with the
# unrelated game) stops apt from removing it for groundhog-messenger.
if [ "$kind" = deb ] && have apt-mark && apt-mark showhold | grep -qx groundhog; then
	die "the groundhog package is on hold: run 'sudo apt-mark unhold groundhog' and rerun"
fi

# --- privileges and prompts -----------------------------------------------------

# Under "curl | sh" stdin is the script, so never let a package manager read it:
# answer prompts from the terminal, or not at all with --yes.
if [ "$assume_yes" = 0 ]; then
	# In a subshell: a failed redirection on the special builtin ":" would
	# otherwise exit this script before the message (dash, POSIX).
	if ! (: </dev/tty) 2>/dev/null; then
		die "no terminal to confirm on: rerun with --yes"
	fi
	printf 'Install these packages? [y/N] ' >/dev/tty
	read -r answer </dev/tty || answer=
	case $answer in
	y | Y | yes | YES) ;;
	*) die "cancelled" ;;
	esac
fi

as_root() {
	if [ "$(id -u)" = 0 ]; then
		"$@"
	elif have sudo; then
		sudo "$@"
	elif have doas; then
		doas "$@"
	else
		die "needs root: run as root or install sudo"
	fi
}

# Package manager prompts (and sudo) read the terminal, never the piped script.
pm() {
	if [ "$assume_yes" = 1 ]; then as_root "$@" </dev/null; else as_root "$@" </dev/tty; fi
}

# --- download and verify ---------------------------------------------------------

paths=
for name in $files; do
	asset=$(printf '%s' "$name" | tr '~' '.')
	say "Downloading $asset"
	fetch "$base/$asset" "$work/$name" || die "download failed: $base/$asset"
	expected=$(awk -v n="$name" '{ f = $2; sub(/^\*/, "", f); if (f == n) { print $1; exit } }' "$work/SHA256SUMS")
	actual=$(sha256 "$work/$name")
	[ -n "$expected" ] && [ "$expected" = "$actual" ] || die "checksum mismatch for $name"
	chmod 644 "$work/$name"
	paths="$paths $work/$name"
done
say "Checksums verified against SHA256SUMS."

# --- install ------------------------------------------------------------------------

# shellcheck disable=SC2086 # $paths is a list of mktemp paths without spaces
case $kind in
deb)
	if [ "$assume_yes" = 1 ]; then
		pm env DEBIAN_FRONTEND=noninteractive apt-get install -y $paths
	else
		pm apt-get install $paths
	fi
	;;
rpm)
	if [ "$assume_yes" = 1 ]; then pm dnf install -y $paths; else pm dnf install $paths; fi
	;;
arch)
	# pacman -U resolves dependencies from the synced repositories; never
	# sync them here (-Sy without -u is a partial upgrade).
	set -- /var/lib/pacman/sync/*.db
	[ -e "$1" ] || die "pacman has no package databases: run 'pacman -Syu' first"
	if [ "$assume_yes" = 1 ]; then pm pacman -U --needed --noconfirm $paths; else pm pacman -U --needed $paths; fi
	;;
flatpak)
	# The bundle's runtime (GNOME Platform) comes from Flathub.
	flatpak remote-add --user --if-not-exists flathub https://dl.flathub.org/repo/flathub.flatpakrepo
	if [ "$assume_yes" = 1 ]; then
		flatpak install --user -y --noninteractive $paths </dev/null
	else
		flatpak install --user $paths </dev/tty
	fi
	;;
esac

say ""
say "Installed $tag."
if [ "$kind" = flatpak ]; then
	say "Run it with: flatpak run org.nostr.Groundhog"
else
	say "Start Groundhog from your applications menu, or run: groundhog"
	say "Grotto, its signer, is installed too."
fi
