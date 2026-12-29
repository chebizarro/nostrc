# Signet release notes

## 0.10.0 (Unreleased)

- Fixed: every NIP-46 sender, paired or not, was charged to the replay budget
  meant for senders with no binding (64 request ids per sender per retention
  window), because the lookup that classifies a sender was called without
  somewhere to put its answer and reported an error. A paired client above
  about one request every four seconds was refused with `replay_full`, and
  `[replay] max_entries_per_client` had no effect. Paired clients are now
  charged to the bound budget.
- A `replay_full` refusal now logs which budget refused: the lane, its marker
  count (and how many are unexpired), the sender's count, both limits, and the
  TTL and skew in force (`[signet] replay full: lane=...`). Behaviour is
  unchanged.
- `[replay] max_entries_per_client` (default 4096) replaces the fixed limit of
  512 request ids per bound client per retention window. With the default
  `ttl_seconds = 600` the fixed limit allowed a client under one signer call a
  second and refused working agents with `replay_full`. Unbound senders keep
  their separate, smaller budget.
- A store written by a Signet linked against SQLCipher 3 (images built on
  Debian bookworm) now opens under SQLCipher 4 (trixie images). On the first
  writable open it is converted in place: the write-ahead log is folded in,
  the original is copied to `<db>.sqlcipher3-backup` (still encrypted with the
  same key), the contents are exported with current parameters, verified with
  an integrity check and renamed over the original. Read-only opens read the
  old format without converting. Set `SIGNET_MIGRATE_SQLCIPHER3_DB=false` to
  refuse instead. Remove the backup once the upgrade is verified. Before this,
  such a store failed with "file is not a database", like a wrong key.
- **Permissions requested at connect.** The third NIP-46 `connect` parameter is
  parsed. An identity policy with `connect_perms = pairing` grants the named
  methods and kinds on the connect that consumes its pairing secret; requests
  the policy does not allow are logged and audited as one list. Default
  behaviour is unchanged: without the setting nothing is granted. A malformed
  permission list now fails the connect with `invalid_params` (it was ignored).

Release candidate `signet-v0.10.0-rc.6` was published on 2026-12-04 from
`5485180e0` (release run 47417687691):
`ghcr.io/chebizarro/nostrc-signet@sha256:291ba126a083d5580d782a11e7f082001dedba8410e36ed41a1586ad5c5eb8a4`
(default) and `@sha256:b41752e0b5a3bcccff4b06576a003ada091a7a02d86f204f8888f0e9b6ca6d1e`
(passkeys), both with verified SLSA provenance and SPDX SBOM attestations. It has
not been drilled on a Droplet; do not promote it before the deployment drills
are rerun (nostrc-yen1w).

Earlier 0.10.0 candidates must not be deployed:

- `signet-v0.10.0-rc.5` (`8fb9a5fcb`, published 2026-12-03, default
  `@sha256:252a17d8fd5e…`, passkeys `@sha256:85b2d48153a9…`): lacks durable replay
  protection (nostrc-17ggo), relay OK confirmation and readiness freshness
  (nostrc-e1ipc, nostrc-4mcbw), and receive backpressure (nostrc-wrssm); its CVE
  exceptions expire 2026-12-08.
- `signet-v0.10.0-rc.4` (`97f2fcf6a`, published 2026-11-30, default
  `@sha256:764192ef1781…`, passkeys `@sha256:ef8b9181543a…`): a live NIP-46
  subscription can stop delivering after a relay reconnect when a stored event is
  dated ahead of the local clock; no CLOSED, readiness stays green (nostrc-c8rjw).
- `signet-v0.10.0-rc.3` (`2696e41ff`, published 2026-11-30, default
  `@sha256:7f051b3b6796…`, passkeys `@sha256:7c4e35772cd5…`): lacks the 2026-11-29
  security-review fixes (SG/GOBJ/LN batches), stateless HMAC challenges
  (nostrc-cn2fa) and the nip19 bech32 leak fix (nostrc-dnux9).
- `signet-v0.10.0-rc.1` (`3ff50b762`, published 2026-11-24, default
  `@sha256:08200a3f5f4f…`, passkeys `@sha256:9203e883865c…`): deployment preflight
  refuses the documented `SIGNET_MLOCK_MODE=required` line in `deploy.env`
  (nostrc-vqbag). rc.3 accepts `required`, `best-effort` or `off`, refuses other
  values and warns when production is not `required`.
- `signet-v0.10.0-rc.2` (`ff9168d49`): the release was refused at the
  vulnerability gate on libzstd1 CVE-2026-124851 and published nothing
  (nostrc-umhg2). rc.3 runtime images apply Debian trixie security updates.

### Incompatible pre-1.0 production changes

- Signet persists admitted NIP-46 and management replay markers across daemon
  restarts. A persistent store now refuses startup with explicit
  `[replay] skew_seconds = 0`; set it to 1..86400 or omit it for the 120-second
  default. Supported deployment preflight still requires 1..120. Cache-only
  behavior is unchanged: zero disables the NIP-46 timestamp check and does not
  provide replay protection through the 270-second stop rule (nostrc-17ggo).
- When enabled, D-Bus TCP now binds to `127.0.0.1` instead of all IPv4
  interfaces. LAN deployments must set `[dbus] tcp_host` (or
  `SIGNET_DBUS_TCP_HOST`) explicitly. TCP `GetToken` and `GetSession` are now
  disabled by default; `tcp_allow_credentials = true` restores transport access
  only, retains normal authorization, and logs a plaintext warning. Unix D-Bus
  is unchanged. Restart to apply either new setting (`nostrc-y0q09`).

- D-Bus `GetSession` no longer mints a Signet token. It contacts the service
  bound to the agent's credential and returns the service's token. Provision
  `--service-url` on credential create/import; existing credentials have no
  endpoint. Calls without a unique binding or a working libcurl exchange fail
  closed. See the [session exchange contract](INTEGRATION.md#session-exchange).
- Disabled-profile HTTP `/bootstrap` no longer accepts a bearer token plus public
  key equality. Clients must send a signed, token-bound server-challenge event
  object in `auth_event` (purpose `signet-bootstrap`); the response rotates the
  pending pairing secret instead of disclosing it. See the README contract.
- CTAP-HID is now default-deny: `SignetFidoCtapHidConfig` requires an explicit
  `owner_group` and per-operation authorization/consent callback. Update API
  callers; device access, channel IDs and claimed request fields are not caller
  authorization. The daemon has no such backend and refuses startup with
  `virtual_ctap=true`; keep that configuration disabled when upgrading.
- Production relay configuration requires `wss://` URLs; insecure relay URLs are rejected.
- Fleet PSK inputs and audit logs must be protected regular files. Unsafe ownership,
  permissions and symlink destinations are rejected; correct these before upgrading.
- A configured passkey service that is unavailable now prevents startup instead of
  silently continuing without that service.

### New functionality

- Provisioners can grant D-Bus `GetToken` and `GetSession` per agent through
  `set-policy`; wildcard policies do not grant either method.
- Provisioners can grant the five D-Bus passkey methods individually per agent
  through `set-policy`, including separate export and import grants.

### Other operator-visible changes

- Signet issues stateless, per-transport HMAC challenges. A request flood no
  longer blocks issuance or invalidates outstanding challenges. The signed
  event format is unchanged; clients must echo the opaque hex string unchanged.
  Challenges remain single-use, expire after 30 seconds, and do not survive a
  daemon restart (`nostrc-cn2fa`).

- Both release images now use digest-pinned Debian 13 (trixie) for the build and runtime (`nostrc-y01id`).
- `[nostr] reconnect_interval_s` is deprecated and ignored with a one-time
  warning. Reconnect timing continues to use libnostr backoff.

This release also includes replay, credential, backup, HTTP resource-bound and
secret/event ownership corrections from the quick-fix integration. No published
release or tag is created by this version declaration.

Signet now prunes credential leases that expired more than 24 hours ago, at
most once per hour, and logs the number removed when non-zero.
