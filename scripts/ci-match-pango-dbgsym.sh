#!/usr/bin/env bash
# Keep the Noble Pango runtime, headers, tools and GIR at one symbolized version.
set -euo pipefail

package=libpangoft2-1.0-0
versions() {
  apt-cache madison "$1" | awk -F '|' '{gsub(/^[[:space:]]+|[[:space:]]+$/, "", $2); print $2}'
}

installed=$(dpkg-query -W -f='${Version}' "$package")
symbols=$(versions "$package-dbgsym")
if grep -Fxq -- "$installed" <<< "$symbols"; then
  exit 0
fi

packages=$(dpkg-query -W -f='${binary:Package}\t${source:Package}\t${db:Status-Status}\n')
pango=()
while IFS=$'\t' read -r binary source status; do
  if [[ $source == pango1.0 && $status == installed ]]; then
    pango+=("$binary")
  fi
done <<< "$packages"
[[ ${#pango[@]} -gt 0 ]]

best=
while IFS= read -r candidate; do
  [[ -n $candidate ]] || continue
  for binary in "${pango[@]}"; do
    available=$(versions "$binary")
    grep -Fxq -- "$candidate" <<< "$available" || continue 2
  done
  if [[ -z $best ]] || dpkg --compare-versions "$candidate" gt "$best"; then
    best=$candidate
  fi
done <<< "$symbols"

if [[ -z $best ]]; then
  echo "::error::No common archive version for installed Pango packages and $package-dbgsym" >&2
  exit 1
fi
echo "::warning::Pango $installed has no matching debug symbols; using $best with matching symbols"
args=("$package-dbgsym=$best")
for binary in "${pango[@]}"; do
  args+=("$binary=$best")
done
sudo apt-get install -y --no-install-recommends --no-remove --allow-downgrades "${args[@]}"
