# Spike: userspace TCP (lwIP) over the FIPS IPv6 shim, no TUN

Prototype for nostrc-28k61, productionised as `fipsd/src/ustack` (nostrc-n64iq.3).
What remains here is the two-process / mixed-mode tool: `spike_peer.c`
(`fipsd_spike_userspace_peer`, one embedded node built by the fipsd assembly with
the userspace stack) and `mixed_tun_interop.sh`, which pairs it with a TUN-mode
fipsd in a Linux network namespace. Built only with
`-DFIPSD_ENABLE_USERSPACE_TCP_SPIKE=ON`. The in-process two-node cases are
`FipsdUstackTest` (`fipsd/tests/test_ustack.c`). Findings and design:
`docs/designs/fips-embedded-ipv6-spike-2026-12-11.md`.
