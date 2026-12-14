#!/usr/bin/env bash
# Spike nostrc-28k61, mixed mode on Linux: a regular TUN-mode fipsd (root, a
# real kernel TUN and fd00::/8 route) and the embedded spike node (no TUN,
# run as the invoking unprivileged user) peered over UDP, inside a throwaway
# network namespace so no host route or interface is touched.
#   kernel TCP client  --fips0 TUN--> fipsd ==mesh==> embedded lwIP listener (echo)
#   embedded lwIP client ==mesh==> fipsd --fips0 TUN--> kernel TCP server (echo)
# Usage: sudo mixed_tun_interop.sh /path/to/fipsd /path/to/fipsd_spike_userspace_peer
# Optional environment: BYTES (default 4 MiB each way); DELAY_MS and LOSS_PCT
# put netem on the namespace's loopback, which carries only the mesh link (UDP
# between the two nodes; the kernel's TCP goes through fips0), so the round
# trip gains 2 x DELAY_MS and each mesh packet is lost with LOSS_PCT percent
# (nostrc-n64iq.12 measurements); see REORDER below. STATS_DIR (an existing directory) collects,
# after the transfers, the namespace's nstat, the netem qdisc and fips0 link
# counters and both nodes' transport and metrics counters (fipsctl beside
# fipsd for the daemon, --stats for the embedded node), and prints a summary
# line of every drop and retransmit count (nostrc-9q3af). With STATS_DIR, PCAP=1
# also captures the headers on lo (the mesh's UDP, whose FMP counters are
# cleartext) and fips0 (the kernel's TCP) for mixed_stats.py to locate gaps.
# The run also prints the close tail (nostrc-gvvki): from the embedded echo
# reading the kernel client's end of stream (its shutdown follows; what is
# still queued is sent by a connection the stack has released to lwIP) to the
# kernel client reading the echo's end.
set -euo pipefail
FIPSD=$(realpath "$1"); PEER=$(realpath "$2")
RUN_AS=${SUDO_USER:?run under sudo so the embedded node can drop back to the invoking user}
BYTES=${BYTES:-4194304}
[ "$(id -u)" = 0 ] || { echo "needs root for the netns and the TUN daemon" >&2; exit 2; }
NS=fips28k61-$$
WORK=$(mktemp -d); chmod 755 "$WORK"
# Keys as in the in-process spike: 1111... is the TUN daemon, 2222... the embedded node.
TUN_NPUB=npub1fu64hh9hes90w2808n8tjc2ajp5yhddjef0ctx4s7zmsgp6cwx4qgy4eg9
cleanup() {
  local rc=$?
  set +e
  # Any failed exit (a wait_for timing out too) shows why before $WORK goes.
  if [ "$rc" != 0 ]; then
    echo "--- fipsd.log"; tail -20 "$WORK/fipsd.log" 2>/dev/null
    echo "--- emb.out"; tail -20 "$WORK/emb.out" 2>/dev/null
    echo "--- emb.err"; tail -20 "$WORK/emb.err" 2>/dev/null
  fi
  [ -n "${LO_CAP:-}" ] && kill "$LO_CAP" "$TUN_CAP" 2>/dev/null
  [ -n "${FIPSD_PID:-}" ] && kill "$FIPSD_PID" 2>/dev/null && wait "$FIPSD_PID" 2>/dev/null
  [ -n "${SERVER_PID:-}" ] && kill "$SERVER_PID" 2>/dev/null
  ip netns del "$NS" 2>/dev/null
  rm -rf "${WORK:?}"
}
trap cleanup EXIT
# Block until a line matching $3 appears in file $2, at most $1 seconds (the
# status is grep's; tail's SIGPIPE on grep's exit is not a failure).
wait_for() { timeout "$1" bash -c 'tail -n +1 -F "$0" 2>/dev/null | grep -q -m1 -e "$1"' "$2" "$3"; }
# Packets the kernel dropped at a full per-CPU input backlog (second column of
# softnet_stat, hex): loopback delivery from netem lands there, outside every
# qdisc, socket and link counter. Host-wide, so read as a before/after delta.
softnet_dropped() { local d=0 _ b _rest; while read -r _ b _rest; do d=$((d + 16#$b)); done < /proc/net/softnet_stat; echo "$d"; }
ip netns add "$NS"
ip -n "$NS" link set lo up
if [ -n "${DELAY_MS:-}${LOSS_PCT:-}" ]; then
  tc -n "$NS" qdisc add dev lo root netem ${DELAY_MS:+delay "${DELAY_MS}ms"} ${LOSS_PCT:+loss "${LOSS_PCT}%"}
  # netem releases a delayed datagram on whichever CPU next runs lo's qdisc (a
  # sender's own transmit, or the qdisc's watchdog timer), and loopback
  # delivery queues it on that CPU's input backlog. Consecutive datagrams of
  # one flow then sit on several CPUs' backlogs and overtake each other, by up
  # to a dozen frames when a vCPU stalls. Over Reno (lwIP offers no SACK) that
  # retransmitted on both sides in about half the 25 ms runs, while fipsd's
  # own traces had every frame sent and received, in counter order, and
  # every drop counter at zero (nostrc-9q3af). A real link keeps a flow on one
  # receive queue, as a NIC's RSS does: steer lo's receive processing to one
  # CPU. REORDER=1 keeps the per-CPU delivery, as a reordering stress.
  if [ -z "${REORDER:-}" ]; then
    ip netns exec "$NS" sh -c 'echo 1 > /sys/class/net/lo/queues/rx-0/rps_cpus'
    RPS=$(ip netns exec "$NS" cat /sys/class/net/lo/queues/rx-0/rps_cpus | tr -d ,)
    [ "$((16#$RPS))" = 1 ] || { echo "lo rps_cpus is $RPS, not CPU 0 alone: the link would reorder" >&2; exit 1; }
    echo "mesh link: lo receive steered to CPU 0"
  fi
  echo "mesh link: netem ${DELAY_MS:+delay ${DELAY_MS}ms }${LOSS_PCT:+loss ${LOSS_PCT}%}${REORDER:+ (per-CPU delivery: reordering)}"
fi

mkdir -m 755 "$WORK/tun"
mkdir -m 700 "$WORK/emb"
(umask 077
 printf '%s\n' 1111111111111111111111111111111111111111111111111111111111111111 > "$WORK/tun/fips.key"
 printf '%s\n' 2222222222222222222222222222222222222222222222222222222222222222 > "$WORK/emb/fips.key"
)

cat > "$WORK/tun/fips.yaml" <<YAML
node:
  identity: {persistent: true}
  control: {enabled: true, socket_path: '$WORK/tun.sock'}
tun: {enabled: true, name: fips0}
dns: {enabled: false}
transports:
  udp: {bind_addr: '127.0.0.1:2121', advertise_on_nostr: false, public: false}
YAML
cat > "$WORK/emb/fips.yaml" <<YAML
node: {identity: {persistent: true}, control: {enabled: false}}
transports:
  udp: {bind_addr: '127.0.0.1:2122', advertise_on_nostr: false, public: false}
peers:
  - npub: '$TUN_NPUB'
    addresses:
      - {transport: udp, addr: '127.0.0.1:2121'}
    connect_policy: auto_connect
YAML
chown "$RUN_AS" "$WORK/emb" "$WORK/emb/fips.key" "$WORK/emb/fips.yaml"

ip netns exec "$NS" "$FIPSD" -c "$WORK/tun/fips.yaml" > "$WORK/fipsd.log" 2>&1 & FIPSD_PID=$!
wait_for 60 "$WORK/fipsd.log" "fipsd running"
TUN_ADDR=$(ip -n "$NS" -6 -o addr show dev fips0 | awk '$4 ~ /^fd/ {sub("/.*", "", $4); print $4; exit}')
if [ -n "${STATS_DIR:-}" ]; then
  softnet_dropped > "$STATS_DIR/softnet.before"
  if [ -n "${PCAP:-}" ]; then
    ip netns exec "$NS" tcpdump -Z root -i lo -s 96 -U -w "$STATS_DIR/lo.pcap" udp > "$STATS_DIR/tcpdump-lo.log" 2>&1 & LO_CAP=$!
    ip netns exec "$NS" tcpdump -Z root -i fips0 -s 128 -U -w "$STATS_DIR/fips0.pcap" tcp > "$STATS_DIR/tcpdump-fips0.log" 2>&1 & TUN_CAP=$!
    wait_for 10 "$STATS_DIR/tcpdump-lo.log" "listening on"; wait_for 10 "$STATS_DIR/tcpdump-fips0.log" "listening on"
  fi
fi
echo "TUN daemon up: fips0 $TUN_ADDR ($(ip -n "$NS" -6 route show | grep -c 'fd00::/8') fd00::/8 route)"

# The kernel's side behind the TUN: an echo server on the daemon's address.
ip netns exec "$NS" python3 -I - "$TUN_ADDR" 7100 > "$WORK/server.log" 2>&1 <<'PY' & SERVER_PID=$!
import socket, sys
s = socket.socket(socket.AF_INET6, socket.SOCK_STREAM)
s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
s.bind((sys.argv[1], int(sys.argv[2]))); s.listen(1); s.settimeout(120)
print("listening", flush=True)
c, peer = s.accept(); c.settimeout(60); n = 0
while True:
    b = c.recv(65536)
    if not b: break
    c.sendall(b); n += len(b)
c.shutdown(socket.SHUT_WR)
print(f"kernel server echoed {n} bytes for {peer[0]}", flush=True)
PY
wait_for 30 "$WORK/server.log" listening

ip netns exec "$NS" sudo -u "$RUN_AS" "$PEER" -c "$WORK/emb/fips.yaml" --peer "$TUN_NPUB" \
  --listen 7200 --connect 7100 --bytes "$BYTES" ${STATS_DIR:+--stats "$WORK/emb/stats"} > "$WORK/emb.out" 2> "$WORK/emb.err" & EMB_PID=$!
wait_for 90 "$WORK/emb.out" "^LISTENING"
EMB_ADDR=$(awk '/^LISTENING/ {print $2; exit}' "$WORK/emb.out")
# The embedded node listens before its link to the daemon is up; until then
# the daemon answers a SYN toward it with Destination Unreachable, which fails
# a kernel connect at once. Its own connect (SYN retries) completing means the
# link and the session are up.
wait_for 90 "$WORK/emb.out" "^CONNECTED"

# A kernel TCP client reaches the embedded node through fips0.
ip netns exec "$NS" python3 -I - "$EMB_ADDR" 7200 "$BYTES" "$WORK/k2e.eof" <<'PY'
import os, socket, sys, threading, time
addr, port, total = sys.argv[1], int(sys.argv[2]), int(sys.argv[3])
data = os.urandom(total)
c = socket.create_connection((addr, port), timeout=60)
t0 = time.monotonic()
def send():
    c.sendall(data); c.shutdown(socket.SHUT_WR)
th = threading.Thread(target=send); th.start()
got = bytearray()
while True:
    b = c.recv(65536)
    if not b: break
    got += b
eof_at = time.monotonic()
with open(sys.argv[4], "w") as f: f.write(f"{eof_at:.6f}\n")
th.join(); dt = time.monotonic() - t0
assert bytes(got) == data, f"echo mismatch: {len(got)} of {total}"
print(f"kernel client -> [{addr}]:{port} via fips0: {total} bytes echoed by the embedded node and verified in {dt:.2f} s")
PY
rc=0; wait "$EMB_PID" || rc=$?
cat "$WORK/emb.out"; wait "$SERVER_PID" 2>/dev/null; SERVER_PID=; cat "$WORK/server.log"
ECHO_EOF=$(awk '/^ECHO_EOF/ {print $2; exit}' "$WORK/emb.out")
[ -n "$ECHO_EOF" ] && [ -s "$WORK/k2e.eof" ] &&
  awk -v a="$ECHO_EOF" '{printf "close tail: %.3f s (embedded echo read EOF -> kernel client read the echo'"'"'s EOF)\n", $1 - a}' "$WORK/k2e.eof"
if [ -n "${STATS_DIR:-}" ]; then
  FIPSCTL=${FIPSCTL:-$(dirname "$FIPSD")/fipsctl}
  softnet_dropped > "$STATS_DIR/softnet.after"
  if [ -n "${LO_CAP:-}" ]; then kill -INT "$LO_CAP" "$TUN_CAP" 2>/dev/null; wait "$LO_CAP" "$TUN_CAP" 2>/dev/null || true; LO_CAP=; fi
  ip netns exec "$NS" nstat -asz > "$STATS_DIR/nstat.txt" 2>&1 || true
  tc -n "$NS" -s qdisc show dev lo > "$STATS_DIR/qdisc.txt" 2>&1 || true
  ip -n "$NS" -s -s link show fips0 > "$STATS_DIR/fips0.txt" 2>&1 || true
  for q in "show transports" "stats metrics" "show links" "show sessions"; do
    printf '%s ' "${q// /_}"; "$FIPSCTL" -s "$WORK/tun.sock" $q 2>&1 | tr -d '\n'; echo
  done > "$STATS_DIR/tun.stats" || true
  cp "$WORK/emb/stats" "$STATS_DIR/emb.stats" 2>/dev/null || true
  cp "$WORK/emb.out" "$WORK/fipsd.log" "$WORK/emb.err" "$STATS_DIR/" 2>/dev/null || true
  python3 -I "$(dirname "$(realpath "$0")")/mixed_stats.py" "$STATS_DIR" || true
fi
grep -q '^VERIFIED' "$WORK/emb.out" && grep -q '^ECHOED' "$WORK/emb.out" && grep -q '^DONE' "$WORK/emb.out" && [ "$rc" = 0 ] \
  || exit 1
echo "mixed TUN/embedded interop: ok"
