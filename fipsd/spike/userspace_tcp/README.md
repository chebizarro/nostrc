# Spike: userspace TCP (lwIP) over the FIPS IPv6 shim, no TUN

Prototype for nostrc-28k61. Not production code. It is built only with
`-DFIPSD_ENABLE_USERSPACE_TCP_SPIKE=ON` and fetches lwIP 2.2.1 at a pinned commit.
For findings, design, the proposed APIs and how to run it, see
`docs/designs/fips-embedded-ipv6-spike-2026-12-11.md`.
