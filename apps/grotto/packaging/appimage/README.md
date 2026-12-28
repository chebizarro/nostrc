# Grotto in the Groundhog AppImage — experimental

`nostrc-h3kh` (Groundhog AppImage bundling GUI, daemon and GStreamer) is
built by the [Groundhog AppImage recipe](../../../../gnome/groundhog/packaging/appimage/README.md).
Launch-on-login is unsupported for this format.
The desktop file here is not the canonical native desktop asset.

## Approval-UI trust in a relocatable bundle

An AppImage is mounted at a different path on every run, so the installed
`<bindir>/grotto` path check (`NIP55L_APPROVAL_UI_PATHS`) cannot match its
approval UI. The signer daemon therefore also trusts the approval UI as the
sibling of its own executable (`nostrc-mevv`, option A):

- At startup `grotto-daemon` resolves its own executable from
  `/proc/self/exe` (it must still name the running file) and pins
  `grotto` in the same directory by path and device/inode. Each run pins the
  file of its own mount.
- A caller may approve only if its `/proc/<pid>/exe` is exactly that path,
  with the pinned device/inode, and the path still names that file. A
  `grotto` elsewhere, a hard link to it, or a sibling replaced or relinked
  after start is refused.
- Anything unresolvable fails closed: a `(deleted)` or unreadable own
  executable, a symlinked or non-regular sibling, or a sibling or directory
  that is group/other-writable or owned by neither root nor the user.

Bundle requirements this places on `nostrc-h3kh`: ship `grotto` and
`grotto-daemon` as regular files in the same directory (`usr/bin`), build the
image root-owned without group/other write permission (appimagetool's
default), and start the daemon from the mounted image rather than an
extracted copy in a shared directory. The trust is exactly as strong as the
daemon binary beside it. See `docs/dbus-interface.md` (*Relocatable bundles*).

## Still required before release

This settles only trusted approver identification for AppImage. Prove the
other §5.11 signer gates: host caller attestation, Secret-portal custody,
activation ownership and browser-host behavior. See
[Flatpak gate details](../flatpak/README.md). Do not bypass the
path/device/inode checks, fall back to an unverified caller or claim that a
bundle launch is signing acceptance. Native packages remain primary.
