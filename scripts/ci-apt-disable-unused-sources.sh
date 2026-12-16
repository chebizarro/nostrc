#!/usr/bin/env bash
# Hosted Ubuntu images preinstall packages.microsoft.com, which no nostrc job
# installs from. Its CDN edges intermittently answer InRelease with 403 ("no
# longer signed"), and the apt wrapper rightly treats any failed index as fatal
# (APT::Update::Error-Mode=any). Disable only whole source files whose every
# active repository is that host; never drop, rewrite or relax another index.
set -euo pipefail
shopt -s nullglob

apt_dir=/etc/apt
host='packages\.microsoft\.com'
disabled="$apt_dir/nostrc-disabled-sources"

repositories() {
  # Active repository URIs from one-line (.list) and deb822 (.sources) entries.
  sed 's/#.*//' "$1" | grep -oE '(^|[[:space:]])([a-z]+\+)*(https?|ftp|file|cdrom|copy|mirror):[^[:space:]]+' || true
}

for source in "$apt_dir"/sources.list.d/*.list "$apt_dir"/sources.list.d/*.sources; do
  repositories "$source" | grep -qE "$host" || continue
  if repositories "$source" | grep -vqE "$host"; then
    echo "::error::$source mixes packages.microsoft.com with other repositories; refusing to drop them" >&2
    exit 1
  fi
  mkdir -p "$disabled"
  echo "::notice::Disabling unused third-party apt source $source" >&2
  mv -- "$source" "$disabled/"
done

for source in "$apt_dir/sources.list" "$apt_dir"/sources.list.d/*.list "$apt_dir"/sources.list.d/*.sources; do
  [[ -f "$source" ]] || continue
  if repositories "$source" | grep -qE "$host"; then
    echo "::error::packages.microsoft.com is still an active apt source in $source" >&2
    exit 1
  fi
done
