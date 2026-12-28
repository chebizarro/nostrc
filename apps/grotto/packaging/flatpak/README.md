# Grotto Flatpak — experimental, release blocked

The manifest ([`../../flatpak/org.nostr.Grotto.yaml`](../../flatpak/org.nostr.Grotto.yaml))
is not a supported signer distribution yet. A build or sandbox launch does not
demonstrate safe caller identification or key custody. Do not use real
identities in sandbox smoke tests or publish it on Flathub yet.

**Architecture (`nostrc-l1azx`):** the Flatpak is a client and approval UI only.
The signer daemon (`org.nostr.Signer`) runs on the host from the native
`grotto` package. A Groundhog or Grotto Flatpak talks to it with
`--talk-name=org.nostr.Signer`. A daemon in a sandbox cannot resolve host
caller PIDs, so it refuses to serve. See the
[design note](../../../../docs/designs/grotto-flatpak-caller-identity-2026-12-27.md).

## Mandatory release gates (§5.11)

All five need source-grounded and installed-system negative/positive evidence:

1. **Host caller attestation**: identify the real host caller across the sandbox
   boundary without trusting caller-supplied names; preserve origin isolation.
   Settled by design: the daemon runs only on the host, and a daemon that cannot
   resolve bus PIDs refuses to serve (tested in a separate PID namespace).
   Installed acceptance with the Flatpak UI is still required.
2. **Trusted approver identification**: prove only the installed trusted GUI can
   approve, export or resume; do not relax absolute-path/device/inode checks.
3. **Secret-portal custody**: prove durable, isolated custody, unlock cancellation,
   migration, export and transport-key non-enumeration using the intended portal.
   `--talk-name=org.freedesktop.secrets` alone is not this proof.
4. **Activation ownership**: prove one session daemon and one approver, host ↔
   sandbox activation, restart and version-skew behavior without name collisions.
5. **Browser-host behavior**: prove native messaging host activation, actual
   executable attestation and independent browser-origin authority end to end.

No gate has installed acceptance attached in G12. See `nostrc-mevv`, `nostrc-9z5w`,
the [packaging plan](../../../../docs/designs/groundhog-packaging-plan-2026-10-05.md)
and [manual matrix](../../../../docs/testing/grotto-manual-acceptance.md).
AppImage's changing mount path is handled for the approval UI by daemon-sibling
trust (see [AppImage](../appimage/README.md)); `nostrc-h3kh` remains deferred.
That does not cover a Flatpak. There the daemon stays on the host and the
sandboxed UI is trusted by its attested Flatpak id (`nostrc-l1azx`).
Snap is only on owner demand. An experimental build is not permission to bypass
any identity/custody check, add a fallback signer, or claim publication success.
