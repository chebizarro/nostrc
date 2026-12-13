# Spike: userspace TCP (lwIP) over the FIPS IPv6 shim, no TUN

Prototype for nostrc-28k61, productionised as `fipsd/src/ustack` (nostrc-n64iq.3).
What remains here is the two-process / mixed-mode tool: `spike_peer.c`
(`fipsd_spike_userspace_peer`, one embedded node built by the fipsd assembly with
the userspace stack) and `mixed_tun_interop.sh`, which pairs it with a TUN-mode
fipsd in a Linux network namespace. Built only with
`-DFIPSD_ENABLE_USERSPACE_TCP_SPIKE=ON`. The in-process two-node cases are
`FipsdUstackTest` (`fipsd/tests/test_ustack.c`). Findings and design:
`docs/designs/fips-embedded-ipv6-spike-2026-12-11.md`.

`mixed_tun_interop.sh` takes `DELAY_MS`/`LOSS_PCT` (netem on the namespace's
loopback, which carries only the mesh's UDP) and `STATS_DIR`, which collects the
namespace's `nstat`, the qdisc, `fips0` and softnet drop counters and both nodes'
control answers (the embedded node's through `--stats`), and prints one summary
of every drop and retransmit count (`mixed_stats.py`). `PCAP=1` adds header
captures of `lo` and `fips0`: the FMP counter is cleartext, so the summary shows
per direction the frames on the wire, counter gaps and frames that arrived
behind a later one (a UDP GSO message shows as its first segment only, so its
other segments count as gaps), and the TCP holes `fips0` saw.

With netem's delay, loopback delivery reorders a flow across CPUs' input
backlogs (nostrc-9q3af): frames fipsd sent and received in counter order were
overtaken by up to a dozen later ones, and Reno over lwIP, which offers no SACK,
retransmitted on both sides in about half the 25 ms runs. The script steers the
loopback's receive processing to one CPU, as a NIC's RSS keeps a flow on one
queue; `REORDER=1` keeps the per-CPU delivery as a reordering stress.
