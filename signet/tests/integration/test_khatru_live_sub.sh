#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Explicit live run (nostrc-c8rjw): one signetd against a real, loopback-only
# Khatru relay for more than five minutes. Never part of the ordinary suite.
set -euo pipefail
daemon=${1:?signetd required}
ctl=${2:?signetctl required}
[[ -x $daemon && -x $ctl ]]
command -v go >/dev/null || { echo 'Go toolchain required; this is not a skipped test' >&2; exit 1; }
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
(cd "$(dirname "${BASH_SOURCE[0]}")/khatru_live" && go build -mod=readonly -o "$work/khatru_live" .)
# 20 s pings and a 30 s read deadline, with gaps beyond it; a client 100 s fast
# wrote the backlog; two disconnects within 30 s; one half-open connection.
TMPDIR=$work "$work/khatru_live" -signetd "$daemon" -signetctl "$ctl" \
  -ping 20s -pong 30s -duration "${SIGNET_KHATRU_DURATION:-420s}" -requests 13 \
  -backlog-skew 100s -close-before 3,4 -freeze-before 8 -reply-wait 100s
