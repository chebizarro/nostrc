#!/bin/sh
# Compare the FIPS compatibility watch set without changing either repository.
# Exit 0: unchanged; 1: watched changes require review; 2: invalid invocation.
set -eu

usage() {
    echo "Usage: $0 [-C <fips-repo>] [<old-rev>] <new-rev>" >&2
    echo "  -C defaults to the current directory; omitted old-rev uses UPSTREAM.md." >&2
    exit 2
}
fail() {
    printf 'fips-upstream-diff: %s\n' "$*" >&2
    exit 2
}

repo=.
while [ "$#" -gt 0 ]; do
    case "$1" in
        -C) [ "$#" -ge 2 ] || usage; repo=$2; shift 2 ;;
        --) shift; break ;;
        -*) usage ;;
        *) break ;;
    esac
done
case "$#" in
    1)
        script_dir=$(CDPATH='' cd "$(dirname "$0")" && pwd) || fail "cannot locate script"
        pin_file=$script_dir/../libfips-core/UPSTREAM.md
        [ -r "$pin_file" ] || fail "cannot read $pin_file"
        old=$(sed -n "s/^Pinned commit: \`\([0-9a-f]\{40\}\)\`$/\1/p" "$pin_file")
        [ -n "$old" ] || fail "missing Pinned commit in $pin_file"
        new=$1
        ;;
    2) old=$1; new=$2 ;;
    *) usage ;;
esac
# Canonicalize before Git calls so relative -C paths work from any directory.
case "$repo" in /*) ;; *) repo=$PWD/$repo ;; esac
repo=$(CDPATH='' cd "$repo" && pwd) || fail "cannot open upstream repository"
old_commit=$(git -C "$repo" rev-parse --verify --end-of-options "$old^{commit}" 2>/dev/null) ||
    fail "invalid old revision: $old"
new_commit=$(git -C "$repo" rev-parse --verify --end-of-options "$new^{commit}" 2>/dev/null) ||
    fail "invalid new revision: $new"

# Normalize both trees to the current crate layout, so a pure move is not
# reported as a wire change. Compare the resolved blobs, including removals.
core_path() {
    if git -C "$repo" cat-file -e "$1:crates/fips-core/src" 2>/dev/null; then
        printf '%s\n' crates/fips-core/src
    else
        printf '%s\n' core/src
    fi
}
old_core=$(core_path "$old_commit")
new_core=$(core_path "$new_commit")
fixed='crates/fips-core/src/noise/mod.rs
crates/fips-core/src/noise/cipher.rs
crates/fips-core/src/noise/handshake.rs
crates/fips-core/src/noise/session.rs
crates/fips-core/src/noise/replay.rs
crates/fips-core/src/proto/link.rs
crates/fips-core/src/proto/codec.rs
crates/fips-core/src/proto/fmp/rekey/ik.rs
crates/fips-core/src/proto/fsp/rekey/xk.rs
crates/fips-core/src/proto/framing.rs
crates/fips-core/src/proto/coord.rs
crates/fips-core/src/proto/rekey/machine.rs
docs/reference/wire-formats.md
docs/reference/nostr-events.md
docs/reference/control-socket.md
docs/reference/native-api.md
docs/reference/configuration.md
CHANGELOG.md'
# Union both trees: additions and removals must be visible, including nested wire.rs.
old_paths=$(git -C "$repo" ls-tree -r --name-only "$old_commit" -- "$old_core/proto/") ||
    fail "cannot list old tree"
new_paths=$(git -C "$repo" ls-tree -r --name-only "$new_commit" -- "$new_core/proto/") ||
    fail "cannot list new tree"
wire_paths=$(printf '%s\n%s\n' "$old_paths" "$new_paths" |
    LC_ALL=C sed 's|^core/src/|crates/fips-core/src/|' |
    LC_ALL=C awk '/^crates\/fips-core\/src\/proto\/.*\/wire\.rs$/')
files=$(printf '%s\n%s\n' "$fixed" "$wire_paths" | LC_ALL=C sort -u)
changed=0
unchanged=0
noise=0
codec=0
link=0
nostr=0
host=0
formats=0
changelog=0
areas=
printf 'FIPS upstream diff: %s -> %s\nRepository: %s\n\n' "$old_commit" "$new_commit" "$repo"
while IFS= read -r file; do
    [ -n "$file" ] || continue
    case "$file" in
        crates/fips-core/src/*)
            suffix=${file#crates/fips-core/src/}
            old_file=$old_core/$suffix; new_file=$new_core/$suffix ;;
        *) old_file=$file; new_file=$file ;;
    esac
    old_blob=$(git -C "$repo" ls-tree "$old_commit" -- "$old_file") || fail "cannot read $old_file"
    new_blob=$(git -C "$repo" ls-tree "$new_commit" -- "$new_file") || fail "cannot read $new_file"
    # ls-tree's fields are mode, type, object ID and path (in that order).
    old_entry=$(printf '%s\n' "$old_blob" | cut -f1)
    new_entry=$(printf '%s\n' "$new_blob" | cut -f1)
    if [ "$old_entry" = "$new_entry" ]; then
        printf 'unchanged %s\n' "$file"
        unchanged=$((unchanged + 1))
    else
        printf 'changed   %s\n' "$file"
        changed=$((changed + 1))
        case "$file" in
            crates/fips-core/src/noise/*) noise=1 ;;
            crates/fips-core/src/proto/codec.rs) codec=1 ;;
            crates/fips-core/src/proto/*/wire.rs|crates/fips-core/src/proto/*/rekey/*.rs|crates/fips-core/src/proto/rekey/machine.rs)
                area=${file#crates/fips-core/src/proto/}
                area=${area%%/*}
                case " $areas " in
                    *" $area "*) ;;
                    *) areas="${areas:+$areas }$area" ;;
                esac
                ;;
            crates/fips-core/src/proto/link.rs|crates/fips-core/src/proto/framing.rs|crates/fips-core/src/proto/coord.rs) link=1 ;;
            docs/reference/wire-formats.md) formats=1 ;;
            docs/reference/nostr-events.md) nostr=1 ;;
            docs/reference/control-socket.md|docs/reference/native-api.md|docs/reference/configuration.md) host=1 ;;
            CHANGELOG.md) changelog=1 ;;
        esac
    fi
done <<EOF
$files
EOF

printf '\nCHANGELOG hunk:\n'
if [ "$changelog" -eq 1 ]; then
    git -C "$repo" --no-pager diff --no-ext-diff --no-textconv --no-color \
        --no-renames --unified=3 "$old_commit" "$new_commit" -- CHANGELOG.md ||
        fail "cannot diff CHANGELOG.md"
else
    printf '(unchanged)\n'
fi
printf '\nDifferential-vector regeneration checklist:\n'
if [ "$changed" -eq 0 ]; then
    printf '(none: watch set unchanged)\n'
else
    if [ "$noise" -eq 1 ]; then printf '[ ] noise vectors (IK, XK, sessions, replay)\n'; fi
    if [ "$codec" -eq 1 ]; then printf '[ ] codec primitives (review archived compatibility fixtures)\n'; fi
    # Word splitting is intentional: areas is a deduplicated list of module names.
    for area in $areas; do printf '[ ] %s vectors\n' "$area"; done
    if [ "$link" -eq 1 ]; then printf '[ ] link + framing + coord vectors\n'; fi
    if [ "$nostr" -eq 1 ]; then printf '[ ] nostr fixtures\n'; fi
    if [ "$host" -eq 1 ]; then printf '[ ] fipsd golden snapshots\n'; fi
    if [ "$formats" -eq 1 ]; then
        printf '[ ] full protocol-vector sweep (including rekey and legacy 0.5.x)\n'
    fi
    if [ "$changelog" -eq 1 ]; then
        printf '[ ] review CHANGELOG for additional vector families\n'
    fi
fi
printf '\nSummary: %s changed, %s unchanged watched files.\n' "$changed" "$unchanged"
[ "$changed" -eq 0 ] || exit 1
