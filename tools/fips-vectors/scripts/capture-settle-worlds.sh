#!/usr/bin/env bash
# Capture the pinned upstream settlement worlds for nostrc-f12v2.8: run every
# test under fips-core's proto::settle::tests (but the guard meta-sweep) with a
# reviewed test-only recorder patched into a disposable checkout, twice, and
# build libfips-core/tests/vectors/settle-world/settle-world.jsonl.gz from the two runs.
# The upstream assertion bodies run unmodified and must pass; the recorder
# changes no behaviour (see the patch header comments and SETTLE.md).
set -euo pipefail
root="$(cd "$(dirname "$0")/../../.." && pwd -P)"
source_repo="${1:-}"
out="${2:-$root/libfips-core/tests/vectors/settle-world/settle-world.jsonl.gz}"
if [[ $# -lt 1 || $# -gt 2 || "$source_repo" != /* || "$out" != "$root"/* ]]; then
  echo "usage: $0 absolute-upstream-repo [absolute-output-file-under-$root]" >&2
  exit 2
fi
for var in FIPS_NODE_FAULTS FIPS_REKEY_FAULTS FIPS_SETTLE_FAULTS FIPS_SETTLE_CANDIDATE; do
  if [[ ${!var+x} ]]; then
    echo "unset $var before capture" >&2
    exit 1
  fi
done
read -r pin toolchain < <(python3 - "$root" <<'CONFIG'
from pathlib import Path
import re, sys, tomllib
root = Path(sys.argv[1])
crate = tomllib.loads((root / 'tools/fips-vectors/Cargo.toml').read_text())
pin = crate['dependencies']['fips-core']['rev']
assert re.fullmatch('[0-9a-f]{40}', pin)
assert f'Pinned commit: `{pin}`' in (root / 'libfips-core/UPSTREAM.md').read_text()
toolchain = tomllib.loads((root / 'tools/fips-vectors/rust-toolchain.toml').read_text())
print(pin, toolchain['toolchain']['channel'])
CONFIG
)
patch="$root/tools/fips-vectors/upstream-patches/$pin-settle-capture.patch"
[[ -f "$patch" ]] || { echo "missing reviewed capture patch: $patch" >&2; exit 2; }
grep -Fq "+const PIN: &str = \"$pin\";" "$patch" || {
  echo 'review/rebase the capture patch and update its PIN for the pin' >&2; exit 2;
}
mkdir -p "$root/build-settle-capture"
work="$(mktemp -d "$root/build-settle-capture/capture.XXXXXX")"
trap 'rm -rf "$work"' EXIT HUP INT TERM
export CARGO_HOME="${CARGO_HOME:-$work/cargo-home}"
# A shared clone reads source objects but owns its checkout; source_repo is
# never fetched, checked out or patched.
git -C "$root" clone --quiet --shared --no-checkout "$source_repo" "$work/upstream"
git -C "$work/upstream" checkout --quiet --detach "$pin"
[[ "$(git -C "$work/upstream" rev-parse HEAD)" == "$pin" ]]
# Zero-context, as the legacy patch, so the stored patch has no trailing-space
# context lines; applied only at the checked exact pin.
git -C "$work/upstream" apply --check --unidiff-zero "$patch"
git -C "$work/upstream" apply --unidiff-zero "$patch"
# The oracle harness is itself qualified first: upstream's 181-name guard
# meta-sweep, in the patched checkout with the recorder off (inert), must turn
# every named test red under its switch and pass each with none.
CARGO_TARGET_DIR="$work/target" cargo "+$toolchain" test \
  --manifest-path "$work/upstream/Cargo.toml" --locked -p fips-core \
  --features slow-tests,test-hooks,ring --lib proto::settle::tests::faults::run:: \
  -- --exact proto::settle::tests::faults::run::every_guard_switch_turns_each_test_it_names_red_and_each_passes_with_none \
  --nocapture > "$work/meta.log" 2>&1 || { tail -40 "$work/meta.log" >&2; exit 1; }
grep -E '^test result: ok\. 1 passed' "$work/meta.log" >&2
for run in a b; do
  mkdir "$work/$run"
  CARGO_TARGET_DIR="$work/target" FIPS_SETTLE_CAPTURE_DIR="$work/$run" \
    cargo "+$toolchain" test --manifest-path "$work/upstream/Cargo.toml" --locked \
      -p fips-core --features slow-tests,test-hooks,ring --lib \
      proto::settle::tests:: -- --skip proto::settle::tests::faults::run:: \
      > "$work/$run.log" 2>&1 || { tail -40 "$work/$run.log" >&2; exit 1; }
  grep -E '^test result: ok\.' "$work/$run.log" >&2
done
python3 -I "$root/tools/fips-vectors/scripts/settle_world.py" build \
  --pin "$pin" --patch "$patch" --list "$work/a.log" --meta "$work/meta.log" \
  "$work/a" "$work/b" "$out"
