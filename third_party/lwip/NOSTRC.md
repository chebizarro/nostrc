# lwIP (BSD-3-Clause): vendored

The userspace TCP/IP stack for the embedded FIPS node (epic `nostrc-n64iq`;
design `docs/designs/fips-embedded-ipv6-spike-2026-12-11.md`). Vendored rather
than fetched, so offline, packaged and VM builds need no network or submodule.

- Upstream: https://github.com/lwip-tcpip/lwip, tag `STABLE-2_2_1_RELEASE`
- Pinned commit and file list: see `VERSION`
- License: BSD-3-Clause (see `COPYING`; also recorded in `debian/copyright`)
- Modifications: none. Upstream's `src/Filelists.cmake` is not vendored, since it
  writes into the source tree and defines its own targets.

nostrc's configuration, port and build live in `fipsd/lwip/` (IPv6 + TCP only,
raw API, `NO_SYS=1`, `IPV6_FRAG_COPYHEADER=1`; every external symbol renamed
`fipsd_lwip_*`). The `fipsd_lwip` archive is built and symbol-checked
(`FipsdLwipSymbolPrefixTest`) but not linked into fipsd.

To refresh: replace `COPYING`, `README`, `src/core` and `src/include` verbatim
from the new upstream commit, bump `VERSION`, then run
`cmake --build <build> --target fipsd_lwip_symbols` to update the prefix list
and `ctest -R LwipSymbolPrefix`. Keep fixes as patches beside the copy, as
`third_party/patches/` does for nostrdb, rather than editing it in place.
