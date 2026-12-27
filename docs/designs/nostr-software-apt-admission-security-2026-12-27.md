# nostr-software-apt: sync/admission split and local repo signer boundary — security design

**Status:** draft for owner review (open questions in §13). **Tracking:** bead
`nostrc-k4p14.16` (P1), which blocks `nostrc-k4p14.3` (libnostr-software
core + CLI) and `nostrc-k4p14.7` (nostr-software-apt). Related:
`nostrc-k4p14.17` (roster authority, denylist), `nostrc-k4p14.13` (Capuchin).
**Parent design:** [zapstore-integration-2026-10-10.md](zapstore-integration-2026-10-10.md)
§3.2 (NsTrustPolicy, NsFetcher privileged hand-off) and §4.1 (apt bridge).
This document refines those sections. It does not reopen owner decisions
Q1–Q7 (parent §12).

**Why this matters.** apt runs whatever a repository signs, as root,
including maintainer scripts. unattended-upgrades runs it with nobody
watching. The local repository signing key is therefore a root-equivalent
trust anchor. Anything that can get that key, or get the holder to sign
something, can run code as root. The design keeps that holder small, cut off
from the network, and checking every input itself.

**Scope.** Processes, users and privileges; the sync → admission interface;
admission checks; index publication; key lifecycle; package bootstrap; the
`nostr-software-stage` staging helper; threat model; failure and recovery;
security tests. **Out of scope:** NIP-82 parsing rules themselves
(`nips/nip82`, `nostrc-k4p14.2`), the roster/denylist *format*
(`nostrc-k4p14.17`), UI wording, and App Center discovery (spike S1).

---

## 1. Grounding: existing conventions this design reuses

| Need | Existing precedent | Used for |
|---|---|---|
| Signature + canonical id check | `nostr_event_check_signature()` (`libnostr/include/nostr-event.h:125`) returns false unless the declared id is canonical *and* the signature verifies | Admission re-verification (§4.2) |
| Parser bounds | `libnostr/include/security_limits.h` (event size, tags, depth) | Event file limits in the spool reader |
| Fuzzing | `docs/fuzzing.md` | Spool reader and inspector harnesses (§12) |
| Hardened system units | `docs/systemd-hardening.md`; `gnome/nostr-homed/systemd/nostr-authd.service.in` | Unit templates (§2.3) |
| Dedicated system users | `gnome/nostr-homed/packaging/sysusers.d/*.conf`, resolved by name with `getpwnam()`, never a hardcoded uid | Service accounts (§2.1) |
| Drop-privilege sandbox for untrusted input | `gnome/nostr-homed/src/porthome/nh_porthome_sandbox.c` (setgroups/setgid/setuid, `PR_SET_NO_NEW_PRIVS`, `PR_SET_DUMPABLE=0`, rlimits, fd closing) | Inspector hardening (§4.4) |
| Peer-credential admission | `SO_PEERCRED` checks in `gnome/nostr-homed/docs/AUTH_PROTOCOL.md` and `apps/relayd/tests/test_session_relay_peercred.c`: credentials checked *before* parsing the payload; default-deny | Inspector socket, stage/policy D-Bus callers |
| Caller identity from the bus, never from arguments | nip55l `src/glib/signer_caller.[ch]` | Policy and stage mechanisms (§7, §8) |
| postinst style | `fipsd/packaging/debian/fipsd.postinst` (copy-if-absent, never clobber operator files, `#DEBHELPER#`) | Bootstrap (§6) |

**Polkit is new to this repository.** No component uses it yet
(`git grep -i polkit` matches only designs and beads). §7 and §8 therefore
define the first polkit actions and a mechanism pattern that later
components can copy.

---

## 2. Processes, users and privileges

### 2.1 Components and accounts

| Component | Account (sysusers.d) | Network | Holds | Package |
|---|---|---|---|---|
| `nostr-software-sync` | `_nostr-software-sync` | **yes** (relays, Blossom) | nostrdb cache, spool writer | `nostr-software-apt` |
| `nostr-software-admit` | `_nostr-software-admit` | **none** (`PrivateNetwork=yes`) | repo signing key (as a systemd credential), admission state, public tree writer | `nostr-software-apt` |
| `nostr-software-inspect@` | `DynamicUser=yes` (ephemeral) | none | nothing persistent | `nostr-software-apt` |
| `nostr-software-policy` (D-Bus `org.nostr.Software.Policy1`) | `_nostr-software-policy` | none | approvals, package reservations | `nostr-software-apt` |
| `nostr-software-stage` (D-Bus `org.nostr.Software.Stage1`) | `_nostr-software-stage` | none | staged files only | `nostr-software-stage` (pulled in by `libnostr-software0`; works without the apt bridge) |
| `nostr-software-apt-ctl` (admin CLI: status, verify, republish, rekey, rebuild) | runs as root, invoked by an administrator | none | — | `nostr-software-apt` |
| apt acquire methods | `_apt` (existing) | — | read-only consumer of the public tree | apt |

No component runs as root continuously. Root runs only in postinst/prerm,
in the explicit admin CLI, and in the consumers we do not own (apt/dpkg,
packagekitd, flatpak-system-helper).

**Invariant P1.** Only `_nostr-software-admit` can read the decrypted
signing key or write the public tree. A compromise of that uid is treated as
root compromise. Everything else in this design exists to keep that uid's
input surface small and authenticated.

**Invariant P2.** The network-facing process (`sync`) decides nothing.
Whatever it writes is treated as attacker-controlled bytes. Widening what
sync fetches can only make admission do more checking. It can never get
something admitted.

### 2.2 Filesystem layout and modes

```
/etc/nostr-software/                         root:root 0755   admin-owned; services read only
  trust.d/*.conf                             root:root 0644   trust drop-ins (parent §4.1)
  sync.conf                                  root:root 0644   relays, limits (non-secret)
/usr/share/nostr-software/
  roster-authority.pub                       dpkg-shipped     trust root for denylist/roster (k4p14.17)

/var/lib/nostr-software/                     root:root 0755
  sync/                                      _nostr-software-sync 0700        nostrdb cache (StateDirectory)
  spool/                                     _nostr-software-sync:_nostr-software-admit 2750
    .incoming/                               sync scratch, ignored by admit
    events/<64-hex event id>.json            0640   raw event JSON exactly as received
    blobs/<64-hex sha256>                    0640   downloaded asset bytes
    status.json                              0640   sync health (untrusted, display only)
    ready                                    0640   touched after each committed batch (path-unit trigger)
  hints/                                     _nostr-software-admit:_nostr-software-sync 2750
    fetch.json                               0640   trusted authors + wanted (pubkey,d,platform) — a hint only
  policy/                                    _nostr-software-policy:_nostr-software-admit 2750
    approvals/<encoded identity>.json        0640
    reservations.json                        0640   Debian Package name → identity
    denylist.json (+ .sig event)             0640   last verified roster-authority denylist
  admit/                                     _nostr-software-admit 0700
    repo-key.cred                            0600   systemd-creds-encrypted signing key (§5)
    state.db                                 0600   SQLite (WAL): high-water marks, tombstones, snapshot log
    tmp/                                     0700   private copy-then-hash area (same filesystem as apt/pool)
    lock                                     0600   flock: one admission/publication at a time
  apt/                                       _nostr-software-admit 0750, ACL u:_apt:r-x, default ACL u:_apt:r-X
    pool/<aa>/<sha256>/<pkg>_<ver>_<arch>.deb       immutable, content-addressed, shared
    by-hash/SHA256/<sha256>                          immutable index blobs, shared
    snapshots/<n>/dists/nostr/{InRelease,Release,Release.gpg}
    snapshots/<n>/dists/nostr/main/binary-<arch>/{Packages,Packages.xz} (hardlinks into by-hash)
    snapshots/<n>/dists/nostr/main/binary-<arch>/by-hash -> ../../../../../by-hash
    snapshots/<n>/dists/nostr/main/dep11/{Components-<arch>.yml.gz,icons-*.tar.gz,by-hash -> …}
    snapshots/<n>/pool -> ../../pool
    current -> snapshots/<n>

/var/cache/nostr-software/stage/             _nostr-software-stage 0755   (CacheDirectory of the stage service)
  <128-bit random hex>/                      0755
    <sha256>.{deb,flatpak}                   0644   staged file, created O_EXCL|O_NOFOLLOW

/etc/apt/keyrings/nostr-software-local.pgp   root:root 0644   public cert(s) only, written by postinst/rekey
/etc/apt/sources.list.d/nostr-software.sources  root:root 0644  written by postinst (not a conffile)
/etc/apt/preferences.d/nostr-software        conffile          pin priority 100
/etc/apt/apt.conf.d/52nostr-software-unattended-upgrades  conffile   origin pattern
```

Rules:

- Directories are created by a shipped `tmpfiles.d` fragment (`d`, `z` and
  `a+` lines). The ACL on `apt/` is set there too, so it is re-asserted at boot
  and on package upgrade. Services never create or chmod their parents.
- **Public tree: only `_apt` can read it (bead requirement).** apt's
  acquire methods drop to `_apt`, and apt's privilege drop sets the
  supplementary groups to the primary group only (`nogroup` on Debian/Ubuntu).
  A group-based grant would therefore not work. A POSIX ACL entry
  `u:_apt:r-X` (plus a default ACL so new files inherit it) grants `_apt`
  read and traverse without making the tree world-readable. `_apt` has no
  write permission anywhere under `/var/lib/nostr-software`. If the
  filesystem lacks ACL support, postinst fails visibly with an explanation
  rather than silently falling back to `0755` (see Q10).
- Every path the signing key passes through is outside `apt/`. The key never
  exists in plaintext on persistent storage (§5).
- `spool/` belongs to sync but has group `_nostr-software-admit` (setgid), so
  admit can read it but never write it. `hints/` is the reverse. The only
  channel from admit to sync is a non-secret hint file.
- `/var/lib/apt/lists/*_Packages` and `/var/lib/dpkg/status` are read
  (read-only) by admit for archive-collision and installed-version checks.
  Both files belong to root and are world-readable. apt has already verified
  the lists against their own `Signed-By`.

### 2.3 systemd units (normative directives)

All units carry the baseline from `docs/systemd-hardening.md`:
`NoNewPrivileges=yes`, `CapabilityBoundingSet=`, `AmbientCapabilities=`,
`ProtectSystem=strict`, `ProtectHome=yes`, `PrivateTmp=yes`,
`PrivateDevices=yes`, `ProtectKernelTunables=yes`,
`ProtectKernelModules=yes`, `ProtectControlGroups=yes`, `ProtectClock=yes`,
`RestrictNamespaces=yes`, `RestrictSUIDSGID=yes`, `LockPersonality=yes`,
`MemoryDenyWriteExecute=yes`, `SystemCallArchitectures=native`,
`SystemCallFilter=@system-service`, `ProtectProc=invisible`,
`ProcSubset=pid`, `UMask=0027`, `LimitCORE=0`. Each unit adds the following.

**`nostr-software-sync.service`** (`Type=notify`, `Restart=on-failure`)
```ini
User=_nostr-software-sync
StateDirectory=nostr-software/sync
ReadWritePaths=/var/lib/nostr-software/spool
ReadOnlyPaths=/var/lib/nostr-software/hints /etc/nostr-software/sync.conf
InaccessiblePaths=/var/lib/nostr-software/admit /var/lib/nostr-software/policy /var/lib/nostr-software/apt /var/cache/nostr-software
RestrictAddressFamilies=AF_UNIX AF_INET AF_INET6
```
Sync keeps long-lived REQ subscriptions with EOSE catch-up as parent §3.2
specifies. It does not poll on timers. It has no D-Bus API. Status
goes into `spool/status.json` and the journal.

**`nostr-software-admit.service`** (`Type=oneshot`; triggered by
`nostr-software-admit.path` and `nostr-software-admit-renew.timer`)
```ini
User=_nostr-software-admit
PrivateNetwork=yes
RestrictAddressFamilies=AF_UNIX
IPAddressDeny=any
LoadCredentialEncrypted=nostr-software-repo-key:/var/lib/nostr-software/admit/repo-key.cred
ReadWritePaths=/var/lib/nostr-software/admit /var/lib/nostr-software/apt /var/lib/nostr-software/hints
ReadOnlyPaths=/var/lib/nostr-software/spool /var/lib/nostr-software/policy /etc/nostr-software /usr/share/nostr-software /var/lib/apt/lists /var/lib/dpkg/status /etc/apt/keyrings/nostr-software-local.pgp
InaccessiblePaths=/var/lib/nostr-software/sync /var/cache/nostr-software
```
`AF_UNIX` is kept only for the journal and the inspector socket. Admit
does not connect to the D-Bus system bus.

**`nostr-software-admit.path`** has `PathChanged=` on `spool/ready`,
`policy/approvals`, `policy/reservations.json`, `policy/denylist.json` and
`/etc/nostr-software/trust.d`. Activation is event-driven, and repeated
triggers coalesce into one oneshot run.

**`nostr-software-admit-renew.timer`** (`OnUnitActiveSec=1d`,
`Persistent=yes`, `RandomizedDelaySec=1h`) runs the same service so it
re-signs before `Valid-Until` (§4.6). This timer drives *local signing
freshness*. It does not poll relays, so it complies with the AGENTS.md rule
against timer polling.

**`nostr-software-inspect.socket` / `nostr-software-inspect@.service`**
```ini
# .socket
ListenSequentialPacket=/run/nostr-software/inspect.sock
SocketUser=_nostr-software-admit
SocketMode=0600
Accept=yes
# @.service
DynamicUser=yes
PrivateNetwork=yes
RestrictAddressFamilies=AF_UNIX
InaccessiblePaths=/var/lib/nostr-software /var/cache/nostr-software /etc/nostr-software
TemporaryFileSystem=/var/lib:ro
MemoryMax=512M
RuntimeMaxSec=120
LimitFSIZE=0
LimitNOFILE=64
```

**`nostr-software-policy.service`** and **`nostr-software-stage.service`**
are D-Bus activated (`Type=dbus`, `BusName=`, `SystemdService=` in the
activation file, the same single-activation-authority pattern as
`nostr-dav.service.in`). Both have `PrivateNetwork=yes`. Each may write only
its own directory. Each system bus policy file
(`/usr/share/dbus-1/system.d/org.nostr.Software.*.conf`) allows *own* only
to its service user and *send* to everyone. Authorization is done by polkit,
not by the bus policy.

---

## 3. The sync → admit interface

The spool is the whole interface. No socket, RPC or shared database exists
between sync and admit.

**Sync writes** (to `.incoming/` with `O_EXCL`, fsync, then `renameat()`
into place):

- `events/<id>.json`: one event, as the exact JSON bytes received in an
  `EVENT` frame. The name is the event id sync computed, which admit does not
  trust.
- `blobs/<sha256>`: one asset body, downloaded by `NsFetcher` (streaming
  SHA-256, `size` and ceiling enforced). Sync checks the hash as an early
  filter. Admit checks it again.
- `status.json`: per-relay EOSE/CLOSED/AUTH state, the last complete
  catch-up time, and errors. Admit and the UI use it for **display only**.
- `ready`: touched after each batch rename completes.

Sync fetches events for authors listed in `hints/fetch.json`, plus NIP-09
deletions (kind 5) by those authors and the ancillary kinds from parent
§3.2. It fetches blobs only for assets whose (pubkey, d, platform) the hint
file lists as wanted. Admit derives the hint file from policy. A corrupted
or widened hint file only changes what sync downloads.

**Admit reads the spool defensively.**

- It holds a dirfd on `spool/` and opens every entry with
  `openat2(…, RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS | RESOLVE_NO_MAGICLINKS)`
  and `O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC`. It accepts only regular files
  (`fstat`, `S_ISREG`). Names must match `^[0-9a-f]{64}(\.json)?$`.
  Anything else (FIFO, device, socket, directory, symlink, bad name) is
  skipped and counted.
- Event files above `NOSTR_MAX_EVENT_SIZE_BYTES` are rejected before
  parsing. Each run has caps on the number of event files and the total
  bytes. When a cap is hit, the run continues with what it has and the
  `spool-overflow` condition is logged (§10).
- **Blobs are copied, never linked or renamed.** Admit reads the blob from
  its fd into `admit/tmp/<random>` (created `O_EXCL`), with a cap of
  `min(asset size tag, configured ceiling)`. It computes SHA-256 over *its
  own copy*, compares it with the asset event's `x` tag, then fsyncs and
  `renameat()`s the copy into `apt/pool/`. A sync process that rewrites the
  spool file during or after the copy cannot change what was hashed. This is
  the TOCTOU guard.
- Admit never deletes from the spool. Sync owns spool garbage collection,
  driven by the hint file and its own age limits.

---

## 4. Admission

### 4.1 Principle: authenticate before you parse heavy formats

Admit must parse event JSON in order to verify signatures. It uses
libnostr's bounded parser for that, and the parser is fuzzed. Admit parses
nothing else of attacker origin until the event chain, trust, approval and
blob hash have all passed. Deb archives, ar/tar/xz/zstd streams and AppImage
squashfs images are parsed **only** inside the key-less inspector (§4.4),
and **only** for blobs that are already authenticated and approved. A
parser exploit through those formats is then reachable only by a publisher
the administrator already approved to run code as root. That publisher has
the capability anyway, through maintainer scripts.

### 4.2 Admission pipeline (ordered; any failure excludes the item and logs a reason code)

For each candidate (an asset that the spool and policy suggest):

1. **Event authenticity.** Parse each needed event (app 32267, release
   30063, asset 3063, deletions 5) from the spool.
   `nostr_event_check_signature()` must return true. The canonical id must
   equal the filename, otherwise the entry is rejected as a mismatched spool
   entry. The event must pass the `nips/nip82` structural validation.
2. **Time sanity.** Reject `created_at > now + 600 s`. Record but do not
   trust `created_at` as a freshness proof.
3. **Authority.** The pubkey must be trusted at the tier required for the
   asset type (`developer` or `porter`, from `/etc/nostr-software/trust.d`
   and policy). It must not appear in the verified denylist (§4.7). For
   nostrc apps, the roster mapping (k4p14.17) must authorize this pubkey for
   this app id. `p`/`zap` tags never confer authority.
4. **Chain (parent §3.1).** App, release and asset have the **same pubkey**.
   Release `i` equals app `d`. Release `d` equals `<i>@<version>`. Asset `i`
   equals release `i`. The asset id appears in the release `e` tags.
   Addressable events resolve newest-`created_at`-wins per (kind, pubkey, d).
   A candidate older than the **high-water `created_at`** that admit has
   already recorded for that coordinate is ignored (§4.5).
5. **Deletions.** A kind 5 deletion counts only if its pubkey matches the
   target event's pubkey. Deleted event ids and coordinates are recorded as
   permanent **tombstones** in `state.db`. A tombstoned event is never
   re-admitted, even if a later spool no longer contains the deletion.
6. **Host match.** The asset `f` platform matches the host
   (`linux-x86_64` → `amd64`, …). The MIME maps to an apt-eligible method
   (pass-through deb, wrapper ELF/AppImage, or archive with `executable`
   when policy allows). Flatpak assets are not apt-eligible.
7. **Identity-bound approval.** An approval record exists in
   `policy/approvals/` for exactly (publisher pubkey, NIP-82 app id `d`,
   Debian `Package` name, install method, source=`apt-bridge`) (§7). The
   `reservations.json` entry for that `Package` names the same identity.
   Admit computes wrapper package names (`nostr-sw-<encoded identity>`,
   parent §3.1) itself. The name `nostr-sw-*` is reserved: a pass-through
   deb that uses the prefix is rejected.
8. **Blob integrity.** Copy-then-hash (§3) into `admit/tmp`. The SHA-256
   must equal `x` and the length must equal `size`.
9. **Inspection.** Pass the verified copy's fd to the inspector (§4.4). It
   returns a bounded JSON description: for debs, the control fields and the
   maintainer-script and trigger inventory; for AppImages, the desktop entry
   fields, icons and architecture; for ELF, the architecture and static/PIE
   flags.
10. **Control-field policy (pass-through debs).**
    - `Package` equals the reserved, approved name.
    - `Version` equals the dpkg mapping of the NIP-82 release `version`
      (parent §3.1; see Q9 on Debian revisions).
    - `Architecture` is the host arch or `all`.
    - `Essential: yes` and `Protected: yes` are forbidden.
    - `Provides`, `Replaces`, `Conflicts` and `Breaks` must not name any
      package or virtual package found in `/var/lib/apt/lists/*_Packages` or
      in `dpkg` status that belongs to another origin, unless an
      administrator override exists for that exact (identity, field, target).
    - `Package` must not collide with an archive package name.
    - These checks run again on **every** publication, because archives
      change. A newly colliding entry is dropped and flagged (§10).
11. **Monotonic version.** See §4.5.
12. **Stage for publication.** Add the entry to the candidate snapshot's
    `Packages`, with admit-generated fields: `Filename`, `Size`, `SHA256`,
    `SHA512`, plus audit fields `X-Nostr-Publisher` (hex pubkey),
    `X-Nostr-App` (`d`) and `X-Nostr-Asset` (event id). Admit renders the
    DEP-11 entry from validated fields. Inspector-provided strings are
    length-limited and escaped, and are never copied verbatim into YAML keys.

Admit builds wrapper debs itself with a deterministic ar/tar writer:

- no maintainer scripts, no triggers, no conffiles;
- payload under `/opt/nostr-software/<encoded identity>/`;
- a `/usr/bin/<name>` symlink, where `<name>` matches
  `^[a-z0-9][a-z0-9+._-]{0,63}$`.

The generated desktop file is composed from validated fields, not copied
from the AppImage. dpkg's own file-conflict refusal is the backstop against
path collisions, because wrappers never declare `Replaces`.

### 4.3 Removals

An entry leaves the index on the next publication when any of these
happens: its approval is revoked, its publisher is untrusted or denylisted,
its event is tombstoned, it newly collides, or its blob fails a periodic
re-hash. Removal from the index **never** uninstalls a package.
`nostr-software-apt-ctl status` and Capuchin flag the affected installed
packages (parent §6).

### 4.4 Inspector boundary

- The inspector is socket-activated per connection with an ephemeral
  `DynamicUser`. It has no network, no view of `/var/lib/nostr-software`,
  no persistent writes, and memory and time caps.
- It first checks `SO_PEERCRED` equals `_nostr-software-admit`, before it
  reads any payload. It accepts exactly one request: a header packet plus
  one fd (`SCM_RIGHTS`). Any other ancillary data fails the request.
- It reads only from the passed fd. Decompression is capped by
  output-size and ratio (zip-bomb guard).
- Output is one JSON packet of at most 1 MiB with a fixed schema. Admit
  validates the schema strictly: no duplicate keys, no unknown fields.
- Admit treats inspector output as untrusted. A lying inspector could
  misreport control fields, but only for an authenticated, approved,
  hash-pinned blob from an approved publisher (§4.1). The publisher
  identity, version and architecture cross-checks still run against the
  signed NIP-82 events.
- Inspector-side hardening follows `nh_porthome_sandbox.c`: dumpable off,
  rlimits, closed fds, no environment.

### 4.5 Monotonicity and rollback state (`admit/state.db`)

| Table | Key | Purpose |
|---|---|---|
| `coord_hwm` | (kind, pubkey, d) | highest `created_at` and event id admitted; older replacements ignored |
| `version_hwm` | (pubkey, app d, Package) | highest version ever admitted (dpkg string + NIP-82 string + sha256) |
| `tombstones` | event id / coordinate | permanent deletion record |
| `snapshots` | n | Date, Valid-Until, InRelease sha256, committed flag |

Rules:

- A new release for an identity must be **strictly greater** than
  `version_hwm` under **both** the NIP-82 Appendix D comparator and
  `dpkg --compare-versions` semantics. If the two orders disagree, the
  release is rejected as `version-order-disagreement`.
- An **equal version with a different sha256** is rejected
  (`version-reuse`): apt would treat the two files as the same package.
- A lower version is never re-added, even if it was never deleted.
  Earlier admitted versions may stay in the index during grace (§4.6), but
  that does not let a downgrade in: pin 100 plus apt's default policy never
  downgrades.
- `min_allowed_version`, when the app event carries it, raises the floor.
- If `state.db` is lost, the rebuild (§10) seeds `version_hwm` from
  `max(installed dpkg version, highest version in the last valid snapshot)`
  so that a reset never lowers the floor below what is installed.

### 4.6 Publication

**Release fields:**

- `Origin: nostr-software`, `Label: nostr-software-local`, `Suite: nostr`,
  `Codename: nostr`, `Components: main`.
- `Architectures:` the host arch plus `all`.
- `Date:` (RFC 2822 UTC) and `Valid-Until: Date + 7 days` (Q3).
- `Acquire-By-Hash: yes`, `NotAutomatic: yes`, `ButAutomaticUpgrades: yes`.
  The last two give priority 100 even if the pin file were removed, so the
  pin is defense in depth.
- `SHA256` and `SHA512` over every index.
- Signed twice: clearsigned to `InRelease`, detached to `Release.gpg`.

**Atomic publication algorithm** (holding `admit/lock`):

1. Write each new index blob to `by-hash/SHA256/<h>` (tmp, fsync, rename;
   skip if present). Content-addressed files are never rewritten.
2. Build `snapshots/.tmp-<n+1>-<rand>/`. Hardlink the canonical index names
   to the by-hash blobs. Create the `by-hash` and `pool` symlinks. Generate
   `Release`, then sign `InRelease` and `Release.gpg`.
3. **Self-verify.** Run apt's verifier (`sqv` or `gpgv`, whichever the host
   apt uses) on `InRelease` against `/etc/apt/keyrings/nostr-software-local.pgp`,
   and re-hash every index named in `Release`. Abort on any mismatch.
4. fsync the tree, `renameat()` the tmp dir to `snapshots/<n+1>`, fsync
   `snapshots/`.
5. Create `current.new` as a symlink to `snapshots/<n+1>`, `renameat()` it
   over `current`, then fsync `apt/`. This is the atomic switch point.
6. Commit the snapshot row in `state.db`.
7. GC: keep every snapshot newer than the **grace period** (default 48 h,
   and always at least the last 3). Delete `by-hash` blobs and `pool` files
   that no retained snapshot references *and* that are older than the grace
   period.

**Why this is safe for concurrent apt.**

- apt reads `current/dists/nostr/InRelease` and then fetches the indexes it
  names. Those fetches go by hash when `Acquire-By-Hash` is set, or by the
  canonical name otherwise.
- By-hash paths resolve through any snapshot to the shared store, which
  still holds every blob that a retained snapshot names.
- Pool paths are content-addressed and shared.
- An apt client that read the previous `InRelease`, even across the
  `current` switch, therefore finds every file it expects with the hash it
  expects.
- `file:` sources make dpkg read debs from the pool in place. The grace
  period has to cover the longest plausible apt/unattended-upgrades
  transaction, which is why the default is 48 h rather than minutes.

**Date monotonicity.** Admit refuses to publish a `Date` earlier than the
last committed snapshot's `Date`. A backward clock produces a
`clock-regression` failure, and the current snapshot stays in place (§10).

**Renewal.** The renew timer republishes when the current snapshot is
more than `validity/2` old, even if nothing changed. Content stays the same;
only `Date` and `Valid-Until` are new.

### 4.7 Denylist and roster input

- Admit verifies the roster-authority denylist and app-id → maintainer
  mapping (format: `nostrc-k4p14.17`) against
  `/usr/share/nostr-software/roster-authority.pub`. That key is a
  dpkg-shipped trust root.
- Sync fetches the denylist from relays. The packages also ship a copy.
- A newer valid denylist triggers immediate republication without the
  affected entries.
- Admit never accepts a denylist whose own timestamp is older than the one
  already recorded. This is rollback protection for revocations.

---

## 5. Signing key lifecycle

**Algorithm and format.** An OpenPGP v4 Ed25519 signing-only primary key
with no subkeys. Ed25519 is accepted by both apt verifiers in the target
releases: `sqv` (the default on Debian 13 and recent Ubuntu, including
26.04) and `gpgv`. For the signing toolchain (Sequoia `sq` versus GnuPG
with an ephemeral `GNUPGHOME`), see Q1. The implementation must not depend
on a long-running agent.

**Generation (postinst).**

1. Create a root-only `mktemp -d` directory under `/run` (tmpfs, mode 0700).
2. Generate the key there. UID: `nostr-software local repository
   (<machine-id-hash-prefix>)`.
3. Export the public cert to `/etc/apt/keyrings/nostr-software-local.pgp`
   (root, 0644).
4. Run `systemd-creds encrypt --name=nostr-software-repo-key --with-key=auto`
   into `/var/lib/nostr-software/admit/repo-key.cred` (owner
   `_nostr-software-admit`, mode 0600). `auto` seals to the TPM2 when one is
   present, otherwise to the host key in `/var/lib/systemd/credential.secret`.
5. Shred the tmpfs copy and remove the directory.

The plaintext secret therefore exists only in root tmpfs during
postinst, and later in admit's `$CREDENTIALS_DIRECTORY`. That directory is
a per-service, non-swappable mount readable only by the service user. It
does not survive the oneshot run. Backups of `/var/lib` do not contain a
usable key. Q2 covers hosts where systemd-creds is unavailable.

**Use.** Admit opens the credential only after the snapshot tree passes
self-checks, at step 2 of §4.6. It feeds the key to the signer over a pipe,
never as a path on disk outside the credentials directory. It never logs key
material, and it closes the key fd before GC.

**Rotation** (`nostr-software-apt-ctl rekey`, root, takes `admit/lock`):

1. Generate the new key and credential as in the generation steps above.
2. Write a keyring containing **old and new** certs to the `Signed-By` file.
3. Swap the credential and publish a snapshot signed by the new key only.
4. Self-verify with a keyring holding only the new cert.
5. Rewrite the `Signed-By` file with only the new cert.
6. Delete the old credential.

Every reader on this machine shares one keyring file, so the overlap lasts
only as long as one publication. Scheduled rotation: none by default (Q4).
Validity freshness comes from `Valid-Until`, not from key expiry.

**Revocation and compromise.** The trust anchor is the `Signed-By` file
only. apt does not consult keyservers or revocation certificates. Removing a
cert from that file **is** revocation. Compromise response
(`nostr-software-apt-ctl rekey --compromised`):

1. Stop and mask sync and admit.
2. Run rekey.
3. Discard all snapshots, `by-hash` blobs and the pool.
4. Rebuild from scratch (§10) with full re-verification.
5. List installed `nostr-software` origin packages and compare them with
   approvals, so the administrator can audit them.
6. Unmask the services.

Because admit-uid compromise counts as root compromise (P1), the tool tells
the administrator that the host itself needs investigation. A rekey alone
does not clean a compromised host.

---

## 6. Bootstrap (postinst / prerm / postrm of `nostr-software-apt`)

**`postinst configure`** steps, in order, each idempotent:

1. `systemd-sysusers` for `_nostr-software-sync`, `_nostr-software-admit`
   and `_nostr-software-policy` (debhelper generates this). Following the
   `fipsd.postinst` precedent, fall back to `adduser --system` where
   sysusers has not run.
2. `systemd-tmpfiles --create` for the layout in §2.2, including the
   `u:_apt` ACL. **Verify** that the ACL took effect (`getfacl`). If it did
   not, fail with an explanation (Q10).
3. If `admit/repo-key.cred` is absent, generate the key (§5). If it exists
   (an upgrade), leave it alone. If the cred exists but the keyring file is
   missing, re-export the public cert from the cred.
4. If `apt/current` is absent, run `nostr-software-admit --init` as the
   admit user (`setpriv --reuid … --regid … --init-groups`, with the
   credential passed through `systemd-run --pipe --wait -p
   LoadCredentialEncrypted=…`). This publishes an **empty, signed** snapshot,
   so the source is valid before the first `apt update`.
5. Write `/etc/apt/sources.list.d/nostr-software.sources` only after step 4
   succeeds. postinst generates the file; it is not a conffile, so it never
   exists without a signed repo behind it.
   ```
   Types: deb
   URIs: file:/var/lib/nostr-software/apt/current
   Suites: nostr
   Components: main
   Signed-By: /etc/apt/keyrings/nostr-software-local.pgp
   ```
6. The pin and unattended-upgrades files are **conffiles**. They do nothing
   unless the source exists:
   ```
   # /etc/apt/preferences.d/nostr-software
   Package: *
   Pin: release o=nostr-software,l=nostr-software-local,n=nostr
   Pin-Priority: 100
   ```
   ```
   // /etc/apt/apt.conf.d/52nostr-software-unattended-upgrades
   Unattended-Upgrade::Origins-Pattern {
       "origin=nostr-software,label=nostr-software-local,codename=nostr,site=";
   };
   ```
   The empty `site=` limits matches to local (`file:`) sources. A remote
   repository that copies our `Origin`/`Label` strings will not match.
   CI must test this (parent §4.1; `nostrc-k4p14.7`) — see §12 B9. Whether
   the pattern is enabled by default is Q5.
7. Enable and start `nostr-software-admit.path`, the renew timer,
   `nostr-software-inspect.socket` and `nostr-software-sync.service`.

**`prerm remove`**:

1. Stop and disable the units.
2. Remove `nostr-software.sources`, so a dead repo whose `Valid-Until`
   expires cannot break `apt update`.

**`postrm purge`**: remove `/var/lib/nostr-software/{sync,spool,hints,admit,apt}`,
the keyring file and policy state. Do not remove the system users (Debian
convention). Installed Nostr packages remain installed and become
"local/obsolete" in apt.

The services never write under `/etc` (parent §4.1). Only root tools do:
postinst, prerm, postrm and `nostr-software-apt-ctl`.

---

## 7. Approvals and trust administration (`nostr-software-policy`)

The apt bridge admits only packages that carry an identity-bound root-install
approval (parent §3.2, §4.1). Those approvals must be written by something
admit trusts. The writer is not sync and not the user session.

**Mechanism.** `org.nostr.Software.Policy1` on the system bus, D-Bus
activated, running as `_nostr-software-policy`. It is the only writer of
`policy/`.

| Method | Polkit action | Default (`allow_any/inactive/active`) |
|---|---|---|
| `ApproveRootInstall(a{sv} binding, s app_event_json, s release_event_json)` | `org.nostr.software.approve-root-install` | `no / no / auth_admin` |
| `RevokeApproval(s identity)` | `org.nostr.software.manage-trust` | `no / no / auth_admin_keep` |
| `SetTrust(s pubkey, s tier)` / `RemoveTrust(s pubkey)` | `org.nostr.software.manage-trust` | `no / no / auth_admin_keep` |
| `MigrateSource(s package, s from_identity, s to_identity)` | `org.nostr.software.approve-root-install` | `no / no / auth_admin` |
| `ListApprovals()`, `ListTrust()` | none | read-only |

Rules:

- **Caller identity comes from the bus** (`GetConnectionCredentials`: uid,
  pid, pidfd where available), never from arguments. This follows nip55l
  `signer_caller`. The polkit subject is `system-bus-name` for the caller.
- **The binding is what the dialog shows.** The service verifies the passed
  app and release events with `nostr_event_check_signature()` and the
  `nips/nip82` chain rules. It derives the binding (publisher npub, app id,
  Debian `Package`, install method) from those events. It then sets polkit
  `details` (`polkit.message` substitutions) from **the derived binding**,
  not from caller-supplied display strings. A compromised Capuchin cannot
  get the administrator to approve "Firefox" while recording a different
  publisher. The dialog text is the full npub, the app id and the exact
  `Package` name. The friendly name is shown only as an unverified label.
- `auth_admin` without `_keep` for root-install approvals: each new
  identity gets a fresh administrator confirmation. This is the
  "runs setup as administrator" consent from Q2.
- **Package reservation.** `ApproveRootInstall` fails with
  `PackageReserved` if `reservations.json` maps the `Package` to a different
  identity. Only `MigrateSource` changes a reservation, so one publisher's
  higher version is never treated as another publisher's update (parent
  §3.2).
- **Records are written atomically** (tmp + fsync + rename in `policy/`).
  Each record carries the approving uid, the time and the event ids it was
  derived from, for audit. Records are **not** version-bound: updates that
  keep the identity flow through without new prompts (Q7).
- `nostr-software-policy` acts as the polkit **action owner**
  (`org.freedesktop.policykit.owner` annotation set to
  `unix-user:_nostr-software-policy` in the `.policy` file). This lets an
  unprivileged mechanism call `CheckAuthorization` for other subjects.
  Confirm the annotation on the minimum polkit version of each target
  release. If it is unsupported, the mechanism has to run as root with the
  same sandbox; that is the fallback (Q11).

Admin drop-ins under `/etc/nostr-software/trust.d/` stay supported for
configuration management (parent §4.1). They can grant trust tiers. They
**cannot** create root-install approvals. Approvals exist only through the
polkit-gated method, or through `nostr-software-apt-ctl approve` run as
root, so every root-install consent is an interactive or explicitly
root-scripted act.

---

## 8. Staging helper (`nostr-software-stage`)

**Purpose (parent §3.2 privileged hand-off).** PackageKit `InstallFiles` and
the Flatpak system helper's bundle install take a **path** and read it as
root. If that path is in the user's home or `/tmp`, any process running as
the user can swap the file between Capuchin's hash check and the root
reader. The stage helper turns "bytes Capuchin verified" into "a path only
the helper can write". This works on PackageKit-only systems without the
apt bridge.

**What it guarantees, and what it does not.** It guarantees that the staged
file has exactly the declared SHA-256 and that no unprivileged uid can
modify it. It does **not** authorize installation. PackageKit still demands
its own polkit action
(`org.freedesktop.packagekit.package-install-untrusted`, normally
`auth_admin`) for local files, and the Flatpak system helper demands its own
bundle-install action. The helper adds no privilege beyond theirs, so its
own polkit default can be lenient.

**API.** `org.nostr.Software.Stage1`, object `/org/nostr/Software/Stage1`,
running as `_nostr-software-stage`:

```
Stage(h fd, s sha256_hex, t size, s purpose) -> (o handle, s path)
    purpose ∈ {"packagekit-install-files", "flatpak-install-bundle"}
Release(o handle) -> ()
```

| Action | Default (`any/inactive/active`) |
|---|---|
| `org.nostr.software.stage` | `no / no / yes` |

**Procedure.**

1. Check polkit for the bus-derived subject (owner annotation as in §7).
   Check per-uid quotas: at most 4 concurrent handles, at most 8 GiB staged,
   and `size` at most the configured ceiling (parent `NsFetcher` ceiling).
2. `fstat` the fd. It must be a regular file. Pipes, sockets and
   directories are rejected. The file's size is **not** trusted. The helper
   reads up to `size + 1` bytes and rejects anything that is not exactly
   `size` bytes.
3. Create `<random 128-bit>/` under the cache dir (0755), then open
   `<sha256>.<ext>` with `openat(dirfd, …, O_CREAT|O_EXCL|O_NOFOLLOW|O_WRONLY, 0644)`.
   `<ext>` comes from `purpose`, never from the caller.
4. Stream-copy from the caller's fd while computing SHA-256. On mismatch,
   unlink the file and return `HashMismatch`. On success, fsync, then
   `fchmod 0444`, and return the absolute path.
5. **Lifetime.** Delete on `Release(handle)`, or when the caller's unique
   bus name disappears (`NameOwnerChanged`), or after a hard TTL of 1 h,
   whichever comes first. These are deadlines on the caller's install
   transaction, never on a relay REQ (parent §4.1). At service start, all
   entries left over from a previous run are removed.
6. Log one journal line per stage and release: uid, sha256, size, purpose
   and handle. Contents are never logged.

The helper does not parse the file. The open question of whether it should
also re-verify the NIP-82 events for audit is Q12.

**Why a dedicated user rather than root-owned files.** Parent §4.1 says
"root-owned". The property that matters is that no uid the caller can
control can write the file. Ownership by a non-login system user that only
this sandboxed service runs as gives that property without a root daemon.
packagekitd and flatpak-system-helper run as root, so they can read it.

**Hand-off.**

- Capuchin or the CLI calls `Stage`.
- It then calls PackageKit `InstallFiles([path])` or libflatpak's
  system-installation `install_bundle(path)`.
- It waits for the transaction to finish, then calls `Release`.
- With the apt bridge installed, debs do not use the stage helper. They
  enter apt through approval plus admission.

---

## 9. Threat model

**Assets.** The repo signing key (root-equivalent), the integrity of the
apt index, the integrity of the approval and reservation store, the
integrity of staged files, and the availability of `apt update`.

**Trust roots.**

- `/etc/apt/keyrings/nostr-software-local.pgp` (local key).
- `/usr/share/nostr-software/roster-authority.pub`.
- Administrator-made trust settings and approvals.
- Publisher keys, and only within their approved identities.

**Not trusted:** relays, Blossom servers, sync, spool contents, the
inspector's output, user sessions, Capuchin, and caller-supplied labels.

| # | Attacker | Capabilities | Mitigations | Residual |
|---|---|---|---|---|
| T1 | **Malicious relay** (or network MITM on a relay or Blossom connection) | Forge, drop, delay or replay events; serve wrong blobs; oversized or malformed frames; send bogus `CLOSED`/`AUTH` frames | Signature and canonical-id verification in sync **and** independently in admit (§4.2.1); SHA-256 of blobs from the signed `x` tag; libnostr ingress limits and invalid-signature bans (`docs/security.md`); multiple relays, dedupe by id; per-relay EOSE/CLOSED/AUTH state; replayed old events stopped by `coord_hwm`, `version_hwm` and tombstones (§4.5) | Withholding all new events (freeze) is undetectable by signature checks alone; see T5 |
| T2 | **Compromised sync process** (RCE through relay or HTTP parsing) | Arbitrary spool contents; symlinks, hardlinks, FIFOs, huge files; rewriting a blob during admit's read; lying `status.json` or hint-driven fetching; withholding; disk filling | No network-to-key path: sync cannot read the key, policy, admit state or the tree (`InaccessiblePaths`, modes); admit re-verifies everything (P2); `openat2` `RESOLVE_BENEATH|NO_SYMLINKS`, regular files only, strict names; copy-then-hash (§3); bounded JSON parsing before authentication, heavy parsing only after authentication and in the inspector (§4.1); `status.json` display-only; hints can only widen fetching; per-run caps | Freeze (T5); disk exhaustion of `/var` (DoS only; Q8); a libnostr JSON parser bug reachable before authentication (fuzzed, bounded) |
| T3 | **Malicious NIP-82 publisher**: (a) untrusted key; (b) trusted but unapproved; (c) approved | (a, b) publish lookalike apps, squat names; (c) ship hostile updates, hijack other packages through control fields, ship parser bombs | (a) not installable, not in the index; (b) not in the index until an administrator approves the exact identity, with the dialog showing the derived npub and `Package` (§7); (c) package reservation per identity; `nostr-sw-*` namespace reserved; archive-collision checks on Package, Provides, Replaces, Conflicts and Breaks against verified archive lists; `Essential`/`Protected` forbidden; architecture and version checks against the signed release; monotonic versions, no version reuse; pin 100 plus `NotAutomatic`; wrappers have no scripts; inspector sandbox with bomb caps; denylist and trust removal drop entries at the next publication | An approved publisher can run root code through maintainer scripts. That is what approval means (Q2 consent). Detection and response rely on the denylist (k4p14.17), not prevention |
| T4 | **Local unprivileged user** | Calls stage and policy over D-Bus; reads world-readable files; races paths in their own dirs; spams prompts; fills the stage dir | No write to the spool, policy, tree, key or stage files; tree readable only by `_apt` (ACL); approvals need `auth_admin` and bus-derived identity; stage reads from an fd and never follows a path, uses random dirs and `O_EXCL`, and enforces quotas, TTL and disconnect cleanup; the stage helper grants no install privilege; sync and admit expose no IPC to users | DoS within quotas; inference of installed Nostr packages from `dpkg` status (world-readable, outside our control) |
| T5 | **Rollback / freeze attacker** (relay, sync, or anyone who can replay old signed data) | Replay old signed releases or app events; withhold new releases and denylists; keep an old repo state served | `coord_hwm`, `version_hwm` and tombstones in admit state (§4.5); denylist timestamp monotonicity (§4.7); `Valid-Until` plus daily re-signing means a dead or wedged admit becomes a visible `apt update` error rather than an index silently served forever (§4.6); `Date` monotonicity; apt never downgrades at pin 100; freshness surfaced in `nostr-software-apt-ctl status` and Capuchin (last full catch-up, newest admitted event per publisher), with a warning past a threshold (Q7) | Total withholding by every relay or by sync cannot be distinguished from "no releases". `Valid-Until` proves admit is alive, not that the Nostr view is fresh. Revocations can be delayed until the next successful sync |
| T6 | **Compromised admit uid** (stated for completeness) | Sign anything; root on next apt run | Minimal surface: no network, no D-Bus, inputs limited to the spool, policy and its own state; no attacker-format parsing in-process except bounded event JSON; key decrypted only into the credential dir per run; rekey `--compromised` procedure (§5) | Equivalent to root (P1) |
| T7 | **Compromised user session / Capuchin** | Request approvals with misleading labels; stage arbitrary bytes | Polkit details come from the event-derived binding (§7); staging adds no install privilege (§8) | The administrator can still be socially engineered into approving a real but unwanted publisher |
| T8 | **Third-party apt repo spoofing `Origin`** | Get auto-upgraded by unattended-upgrades or pinned like ours | `site=` constraint in the u-u pattern; `Signed-By` scoping; adding a repo already requires root | The pin line matches on strings and can be spoofed by an administrator-added repo (Q14) |

---

## 10. Failure modes and recovery

| Failure | Effect | Detection | Recovery |
|---|---|---|---|
| Relays unreachable / sync down | No new admissions; current index stays valid; renewals continue | `status.json`, `apt-ctl status`, Capuchin freshness warning | Automatic reconnect with backoff (sync); nothing needed in admit |
| Admit down or wedged | No renewals; after `Valid-Until`, `apt update` reports an expired Release for this source and exits non-zero (breaks automation that checks exit codes) | Renew timer failure in the journal; `apt-ctl status` shows time to expiry; warning at < 2 days | Fix admit; `apt-ctl republish`. Last resort: `apt-ctl disable-source` (root) removes the `.sources` file |
| Crash or power loss mid-publication | `current` points at the previous complete snapshot (the switch is a single rename) | On start: leftover `.tmp-*` dirs | Admit deletes `.tmp-*`, verifies `current`, and continues |
| `current` dangling or invalid signature | apt errors | Admit startup self-check (§4.6 step 3 run against `current`) | Repoint to the newest snapshot that verifies; otherwise rebuild |
| Disk full | Publication aborts before the switch; `current` unchanged | Admit error `enospc` | Free space; next trigger republishes. GC never deletes anything a retained snapshot references |
| Clock moved backwards | Publication refused (`clock-regression`); renewals stop | Admit error | Fix the clock; if the clock was wrong into the future, `apt-ctl republish --accept-date-reset` (root, logged) |
| Credential cannot be decrypted (TPM cleared, host key lost, disk restored to other hardware) | Admit cannot sign | Admit start failure | `apt-ctl rekey` (new key; the old cert is dropped from the keyring) |
| `state.db` corrupt or lost | Rollback floors unknown | SQLite integrity check at start | `apt-ctl rebuild`: seed `version_hwm` from installed and last-snapshot versions (§4.5), re-verify the spool, republish. Tombstones are lost, so re-sync deletions before admitting (rebuild waits for a complete catch-up reported in `status.json`, and still fails closed per item) |
| Spool corrupt or hostile | Items fail verification and are skipped | Reason-coded counters | Sync re-fetches; `apt-ctl purge-spool` (root) |
| Spool overflow (caps hit) | Partial admission this run | `spool-overflow` log | Investigate sync (possible T2); raise caps deliberately |
| Inspector unavailable or crashing | Items needing inspection are not admitted (fail closed); existing entries remain | Admit `inspect-unavailable` | Fix the unit; next trigger |
| Archive collision appears later (distro adds the same name) | Entry dropped at next publication; installed package flagged | Admit `archive-collision` | Administrator `MigrateSource` or an explicit override |
| Approval revoked / publisher denylisted | Entry dropped; installed package flagged, not removed | Policy change triggers admit | Administrator decides on removal |
| ACL unsupported | postinst fails | postinst message | Use an ACL-capable filesystem or decide Q10 |
| Package removed (not purged) | `.sources` removed by prerm, so `apt update` keeps working | — | Reinstall re-creates the source from existing state |

All error states keep the last good snapshot published until its
`Valid-Until`. No failure path leaves apt with a partially written index.

---

## 11. Implementation notes (non-normative)

- **Where the code lives.** `gnome/nostr-software/` hosts the shared core
  (`libnostr-software`, `nostrc-k4p14.3`). The apt bridge executables
  (`nostr-software-sync`, `-admit`, `-inspect`, `-policy`, `-apt-ctl`) go
  under `gnome/nostr-software/apt/`, and `nostr-software-stage` under
  `gnome/nostr-software/stage/`.
- **Library linkage.** Admit links only libnostr, `nips/nip82`, a
  SHA-2/OpenPGP-signing dependency and SQLite. It must **not** link libsoup,
  libwebsockets, `GNostrPool` or GIO networking. A linker check in the build
  enforces this (B2).
- **Shared logic.** Admission checks are one C module shared by admit and
  `nostr-software install` (CLI preview: "would this be admitted?"), so the
  UI and the boundary cannot disagree.
- **Reason codes** are a stable enum, logged and shown by
  `apt-ctl status`.
- **Versioning.** This document is documentation-only, so no component
  version changes. The components it specifies start at `0.1.0` when they
  land (parent §11).

---

## 12. Test plan (security tests per boundary)

These run as focused local tests through `scripts/test-gate.sh`. Container
or VM checks that need apt, dpkg, polkit or systemd belong to a separate
acceptance bead with a named environment (AGENTS.md: implementation and
installed-system acceptance are separate beads).

**B1. Sync sandbox.**

- Run as `_nostr-software-sync` under the real unit, and confirm it cannot
  open `admit/repo-key.cred`, `admit/state.db`, `policy/*`, or any path
  under `apt/` for writing.
- Run `systemd-analyze security` and assert the listed directives are
  present. This is a presence check, not a score target.
- The Nostr protocol review (`nostr-protocol-smells`) is required before
  merge (AGENTS.md).

**B2. Admit isolation.**

- The unit has no network: a test connect fails.
- The admit binary does not link libsoup, libwebsockets or gio-networking
  (link-map check).
- The admit unit does not access the system bus.

**B3. Spool hostility** (admit unit tests with a fake spool):

- Event id/filename mismatch, bad signature, non-canonical id, oversized
  event, too many tags.
- Symlink, hardlink to a foreign file, FIFO, directory, device node.
- Non-hex names.
- Blob over its size tag, blob hash mismatch.
- **Blob rewritten during copy**: a test hook pauses mid-read and the
  "sync" rewrites the file. Admit's hash covers its copy and rejects.
- Per-run caps.
- libFuzzer harness over the spool event reader (`docs/fuzzing.md`).

**B4. Chain and authority.**

- App, release and asset with differing pubkeys.
- A `p`-tag "authorizing" a different key.
- Release `i`≠app `d`; `d`≠`i@version`; asset missing from the release `e`
  tags.
- Future `created_at`; older addressable replacement after a newer one.
- Kind 5 from another pubkey is ignored; a tombstoned event replayed without
  its deletion is not resurrected.
- Untrusted key; denylisted key; roster-unmapped key for a nostrc app id.

**B5. Approvals and reservations.**

- No approval → excluded.
- Approval for a different publisher, app id, Package or method → excluded.
- A second identity using a reserved Package → `PackageReserved`.
- `MigrateSource` path.
- A trust.d drop-in cannot create an approval.

**B6. Control fields and versions.**

- Version not equal to the mapped release version; architecture mismatch.
- `Essential`/`Protected`.
- Package, Provides, Replaces, Conflicts or Breaks naming a package from a
  fixture `/var/lib/apt/lists` file.
- `nostr-sw-*` squatting.
- Lower version; equal version with a different hash; NIP-82 and dpkg order
  disagreement (prerelease numerics, build metadata).
- `min_allowed_version`.
- Rebuild never lowers `version_hwm` below the installed version.

**B7. Inspector.**

- Peer-credential rejection (a non-admit uid connects).
- Extra ancillary data.
- Zip/xz/zstd bombs hit the caps.
- Malformed ar, tar and squashfs.
- Output schema violations rejected by admit.
- libFuzzer harness over the deb and AppImage metadata extractors.

**B8. Publication** (container with apt):

- Crash injection after each step of §4.6: `apt-get update` succeeds and
  sees either the old or the new state, never a mix.
- An `apt-get update` loop running concurrently with repeated publications
  yields no `Hash Sum mismatch` or missing-file errors (parent §4.1 "CI runs
  apt update during publication").
- Retained snapshots still resolve after GC.
- `Valid-Until` is present and bounded. A deliberately expired snapshot
  makes apt fail, proving apt enforces it.
- Backward clock → refusal.
- Self-verify failure (wrong key) → `current` unchanged.

**B9. Bootstrap** (container):

- Fresh install creates the users, dirs and ACL (`getfacl`), the cred, the
  keyring, the empty signed snapshot, then the sources file.
- `apt-cache policy` shows 100.
- `apt-get update` runs sandboxed as `_apt`, with no "unsandboxed as root"
  warning.
- An unprivileged test user cannot list `apt/`.
- `unattended-upgrade --dry-run -d` selects an approved update from the
  local origin. It ignores a remote repo with the same Origin/Label
  (the `site=` check).
- `remove` deletes the `.sources` file; `purge` removes state.

**B10. Key lifecycle.**

- The cred is unreadable by sync, `_apt` and the test user.
- No plaintext key remains on disk after postinst (scan `/var/lib`, `/tmp`,
  `/run`).
- Rekey: overlap, then old cert removed; apt keeps verifying throughout.
- `--compromised` discards snapshots and rebuilds.
- Undecryptable cred → visible failure.

**B11. Policy mechanism** (polkit test harness / `pkcheck` in container):

- Unauthorized caller denied.
- Polkit details match the event-derived binding even when the caller
  passes a misleading label.
- Forged or broken-chain events rejected.
- Atomic record writes.
- Caller uid taken from the bus, never from args.
- Owner annotation honoured on each target polkit version.

**B12. Stage helper.**

- Polkit inactive-session denial.
- Pipe, socket or directory fd rejected.
- File longer or shorter than `size`; hash mismatch → no file left.
- The returned path is not writable by the caller; its parent dir is not
  writable by the caller.
- Quotas; cleanup on `Release`, on caller disconnect and on TTL; cleanup of
  leftovers at start.
- End-to-end with PackageKit `InstallFiles` and libflatpak system
  `install_bundle` on the staged path (acceptance environment).

---

## 13. Open questions for the owner

1. **Signing toolchain.** Sequoia (`sq`, matching apt's `sqv` on current
   Debian/Ubuntu) or GnuPG with an ephemeral `GNUPGHOME`? Recommendation:
   Sequoia, falling back to GnuPG only where `sq` is not packaged.
2. **Key at rest.** Require `systemd-creds` (TPM2 or host key) and refuse
   to install without it? Or allow a plain `0400` key file owned by admit
   on systems without it? Recommendation: require it. Every target
   release's systemd supports it.
3. **`Valid-Until` window.** 7 days, re-signed daily, is proposed. Shorter
   windows detect a dead admit sooner. Longer ones break `apt update` less
   often when admit fails. Is 7 days acceptable?
4. **Scheduled key rotation.** None, with rotation only on demand or
   compromise, is proposed. Do you want annual automatic rotation?
5. **unattended-upgrades by default.** Q7 says porter debs auto-update
   after the first confirmation. Should the origin pattern be active on
   install, or opt-in through debconf or a setting?
6. **Inspector isolation.** A socket-activated `DynamicUser` service is
   proposed, and works on every systemd target. Is that acceptable, or do
   you prefer an in-process Landlock+seccomp child, with fewer moving parts
   but a kernel-feature dependency?
7. **Freeze policy.** At what age of the last complete catch-up, or of the
   denylist, should the UI warn? Should a stale denylist block *new* first
   installs?
8. **Spool disk quota.** Rely on per-run caps plus sync self-limits (the
   proposal), or require a hard quota (a separate filesystem or project
   quota) for `spool/`?
9. **Debian revisions on pass-through debs.** Require `Version` to equal
   the mapped NIP-82 version exactly, or allow a `-N` Debian revision
   suffix? Deployed Zapstore debs may carry one.
10. **Public tree confidentiality.** Keep the `_apt`-only ACL (postinst
    fails on filesystems without ACLs)? Or accept a world-readable `0755`
    tree, which is never writable?
11. **Polkit owner annotation.** If the minimum polkit on a target release
    lacks `org.freedesktop.policykit.owner`, may the policy and stage
    mechanisms run as root (sandboxed)? Or should those releases be
    dropped?
12. **Stage helper verification.** Should `Stage` also receive and verify
    the NIP-82 events (for audit logs and to refuse obviously unrelated
    bytes)? It grants no install privilege either way.
13. **Approval carry-over.** When the apt bridge is installed on a system
    that already approved debs through the PackageKit route, should those
    approvals be imported silently? Or should each need one new
    `auth_admin` confirmation (proposed: re-confirm)?
14. **Origin spoofing via the pin.** apt pins cannot be scoped by
    `Signed-By`. Is the residual risk from an administrator-added repo
    copying `Origin: nostr-software` acceptable? Or should the Origin
    include a per-machine random suffix written by postinst?
