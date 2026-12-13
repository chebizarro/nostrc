"""Summarise a mixed_tun_interop.sh STATS_DIR (nostrc-9q3af): the kernel's TCP
retransmit and UDP buffer counters in the namespace, netem's and fips0's drops,
the embedded lwIP line, and every nonzero drop/error/full/refusal counter in
both nodes' control answers. Usage: mixed_stats.py STATS_DIR"""
import json, os, re, sys

d = sys.argv[1]
def read(name):
    try:
        with open(os.path.join(d, name)) as f: return f.read()
    except OSError: return ""

NSTAT = ["TcpRetransSegs", "TcpExtTCPRenoRecovery", "TcpExtTCPSackRecovery", "TcpExtTCPOFOQueue",
         "TcpExtTCPLostRetransmit", "TcpExtTCPFastRetrans", "TcpExtTCPTimeouts", "TcpExtTCPSACKReorder",
         "TcpExtTCPRenoReorder", "TcpExtTCPDSACKRecv", "TcpExtTCPWantZeroWindowAdv",
         "UdpSndbufErrors", "UdpRcvbufErrors", "UdpInErrors", "UdpMemErrors"]
nstat = {}
for line in read("nstat.txt").splitlines():
    f = line.split()
    if len(f) >= 2 and f[1].isdigit(): nstat[f[0]] = int(f[1])
out = ["kernel " + " ".join(f"{k.replace('TcpExt', '')}={nstat.get(k, 0)}" for k in NSTAT)]
m = re.search(r"dropped (\d+), overlimits (\d+)", read("qdisc.txt"))
out.append(f"netem dropped={m.group(1) if m else '?'}")
link = read("fips0.txt").split()
def after(tag, index):
    # `ip -s -s link`: "RX: bytes packets errors dropped ..." then the values.
    try:
        i = link.index(tag); return link[i + index]
    except (ValueError, IndexError): return "?"
out.append(f"fips0 rx_dropped={after('RX:', 0 + 9) if 'RX:' in link else '?'} tx_dropped={after('TX:', 0 + 9) if 'TX:' in link else '?'}")
for line in read("emb.out").splitlines():
    if line.startswith("ustack "): out.append("emb " + line)

WANT = re.compile(r"drop|fail|full|error|backpressure|reject|refus|replay|overflow|lost|exceed|stale|clamp|kernel_drops", re.I)
def walk(v, path, sink):
    if isinstance(v, dict):
        for k, x in v.items(): walk(x, f"{path}.{k}" if path else k, sink)
    elif isinstance(v, list):
        for i, x in enumerate(v): walk(x, f"{path}[{i}]", sink)
    elif isinstance(v, (int, float)) and not isinstance(v, bool) and v and WANT.search(path.rsplit(".", 1)[-1]):
        sink.append(f"{path}={v}")
for node, name in (("tun", "tun.stats"), ("emb", "emb.stats")):
    sink = []
    for line in read(name).splitlines():
        q, _, body = line.partition(" ")
        try: walk(json.loads(body), q, sink)
        except ValueError: sink.append(f"{q}=<unparsed>")
    out.append(f"{node} " + (" ".join(sink) or "no drop counters"))
try:
    out.append(f"softnet dropped={int(read('softnet.after')) - int(read('softnet.before'))}")
except ValueError: pass

def pcap(name):
    """(timestamp, linktype, bytes) per record of a classic pcap file."""
    import struct
    try:
        with open(os.path.join(d, name), "rb") as f: data = f.read()
    except OSError: return
    if len(data) < 24: return
    magic = struct.unpack("<I", data[:4])[0]
    e = "<" if magic in (0xa1b2c3d4, 0xa1b23c4d) else ">"
    nano = struct.unpack(e + "I", data[:4])[0] == 0xa1b23c4d
    link = struct.unpack(e + "I", data[20:24])[0]
    at = 24
    while at + 16 <= len(data):
        sec, frac, incl, _ = struct.unpack(e + "IIII", data[at:at + 16]); at += 16
        yield sec + frac / (1e9 if nano else 1e6), link, data[at:at + incl]; at += incl

def ip_payload(link, b):
    """(version, src, dst, proto, payload, payload_len_on_wire) from a captured frame."""
    if link == 1: b = b[14:]          # Ethernet (lo)
    elif link == 113: b = b[16:]      # Linux cooked
    if not b: return None
    v = b[0] >> 4
    if v == 4:
        ihl = (b[0] & 15) * 4
        return 4, b[12:16], b[16:20], b[9], b[ihl:], int.from_bytes(b[2:4], "big") - ihl
    if v == 6 and len(b) >= 40:
        return 6, b[8:24], b[24:40], b[6], b[40:], int.from_bytes(b[4:6], "big")
    return None

# The mesh on lo: each direction's FMP established-frame counters (cleartext:
# phase, flags, u16 length, u32 receiver index, u64 LE counter at offset 8),
# in capture order, which on a netem root qdisc is after the delay.
fmp = {}
for ts, link, b in pcap("lo.pcap") or ():
    p = ip_payload(link, b)
    if not p or p[3] != 17 or len(p[4]) < 8 + 16: continue
    sport, dport = int.from_bytes(p[4][0:2], "big"), int.from_bytes(p[4][2:4], "big")
    u = p[4][8:]
    if (u[0] & 0x0f) != 0: continue     # established frames only (phase 0)
    key = (sport, dport, int.from_bytes(u[4:8], "little"))
    fmp.setdefault(key, []).append((int.from_bytes(u[8:16], "little"), ts))
for (sport, dport, idx), seq in sorted(fmp.items()):
    if len(seq) < 100: continue
    seen, top, late, dup = set(), -1, 0, 0
    for c, _ in seq:
        if c in seen: dup += 1; continue
        seen.add(c)
        if c < top: late += 1
        top = max(top, c)
    gaps = (max(seen) - min(seen) + 1) - len(seen)
    out.append(f"lo {sport}->{dport} idx={idx:08x} frames={len(seq)} counter_gaps={gaps} late={late} dup={dup}")

# fips0: the kernel's TCP. A flow the kernel sends is captured before the TUN
# daemon reads it; one the embedded node sends, after the daemon wrote it. A
# hole is a data segment past every byte seen so far; late, one at or below.
tcp = {}
for ts, link, b in pcap("fips0.pcap") or ():
    p = ip_payload(link if link != 1 else 101, b)
    if not p or p[3] != 6 or len(p[4]) < 20: continue
    t = p[4]
    hl = (t[12] >> 4) * 4
    n = p[5] - hl
    if n <= 0: continue
    import ipaddress
    key = (str(ipaddress.ip_address(p[1])), int.from_bytes(t[0:2], "big"), int.from_bytes(t[2:4], "big"))
    tcp.setdefault(key, []).append((int.from_bytes(t[4:8], "big"), n, ts))
for (src, sport, dport), segs in sorted(tcp.items()):
    base = segs[0][0]; top = 0; holes = late = 0; first_hole = None
    for seq, n, ts in segs:
        rel = (seq - base) % (1 << 32)
        if rel > top:
            holes += 1
            if first_hole is None: first_hole = ts - segs[0][2]
        elif rel < top: late += 1
        top = max(top, rel + n)
    out.append(f"fips0 [{src}]:{sport}->{dport} segments={len(segs)} bytes={top} holes={holes} late={late}"
               + (f" first_hole_at={first_hole:.3f}s" if first_hole is not None else ""))
print("STATS " + "\nSTATS ".join(out))
