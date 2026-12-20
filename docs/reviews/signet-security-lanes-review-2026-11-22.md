# Signet security lanes — adversarial review (2026-11-22)

## Context / scope

- **Range:** `5cb00fced..358ac1d37` in worktree `.repoprompt-worktrees/nostrc/sec-integration`
  (merges of `sec/bootstrap`, `sec/device`, `sec/nip46`; 38 files, +1773/−270).
- **Lanes under test:** d1g76, nmefa, 6dx4o, mnr6a, k2d0c, qe8yy.
- **Mode:** report-only. No source edits, `bd` writes or git state changes. Nothing was built or run;
  every finding comes from reading the code and checking call sites. Line numbers refer to `358ac1d37`.
- **Protocol lens:** AGENTS.md "Nostr protocol behavior" / `nostr-protocol-smells`. The NIP-46 changes
  touch connect admission and message hygiene, not relay subscription handling. No new polling,
  timeout-close, ignored OK/CLOSED or dedup smells came in. The replay check (`rr == SIGNET_REPLAY_OK`)
  still runs before any pairing state changes, and refusals return explicit NIP-46 errors.

Severity: **Blocking**: an exploitable regression or a fix claim that fails in deployment.
**Major**: the claim is incomplete or there is a realistic abuse path. **Minor**: hardening, test or doc gaps.

## Summary

| # | Sev | Lane | Finding |
|---|-----|------|---------|
| B1 | Blocking | d1g76 / nmefa | An unauthenticated client on the internet can lock any named agent out of `/bootstrap` and `/auth` by keeping the 4-per-agent challenge cap full |
| M1 | Major | d1g76 | D-Bus TCP and NIP-5L issue challenges for arbitrary, unprovisioned agent IDs, so the shared 1,024 global cap can be filled locally and every transport is denied |
| M2 | Major | mnr6a / nmefa | Bootstrap server JSON (raw token, fresh bunker URI and secret, session token) is freed without wiping |
| M3 | Major | qe8yy | `test_backup_upload.py` is not registered in CMake, meson or CI, so the read-back fix has no automated regression test |
| m1 | Minor | d1g76 | Consumed challenges keep holding cap slots until their TTL ends, so honest retries lock an agent out of itself |
| m2 | Minor | nmefa | A failure after the claim burns the token and may already have rotated the pending secret, leaving the agent stranded |
| m3 | Minor (pre-existing) | nmefa | The plaintext `bootstrap_tokens.handoff_secret` copy persists, and the connect-time handoff consumption can no longer be reached |
| m4 | Minor | 6dx4o | Legacy rows with a NULL `agents.pubkey` can never pair (fails closed, but there is no diagnostic or backfill hook) |
| m5 | Minor | mnr6a | Jansson and JSON-GLib internal scratch buffers are still freed without wiping; `nip46_msg.c` does not document this limit |
| m6 | Minor | k2d0c | `owner_group` is only checked for existence; ownership of the hidraw node is never enforced |
| m7 | Minor | qe8yy | The upgrade path's local-only backup overwrites the off-host receipt |
| m8 | Minor | d1g76 / nmefa | Test gaps: the periodic-cleanup test waits on the wall clock; claim-vs-rotate is only tested sequentially |

---

## Findings

### B1 — Blocking: targeted lockout through the per-agent challenge cap (d1g76, breaks nmefa)

- `signet/src/nostr_auth.c:96-111`: `signet_challenge_issue` refuses once an agent has 4 unexpired
  challenges, and by design never evicts.
- `signet/src/bootstrap_server.c:311-330`: `GET /challenge?agent_id=` needs no authentication. Its
  only gate is "agent is provisioned" (`signet_store_get_agent_meta`, line 320). At the cap it returns 429.
- `signet/deploy/Caddyfile:24-31`: `/bootstrap /challenge /auth` are proxied from `0.0.0.0`. There is no
  rate limit, and the daemon sees every client as `127.0.0.1`.
- `/bootstrap` now requires a signed challenge (nmefa). `/auth` re-authentication needs one too.

**Attack:** send `GET /challenge?agent_id=<victim>` 4 times every 30 s, about 8 requests a minute.
After that, every honest `/challenge` call for that agent gets a 429, so the agent cannot bootstrap and
cannot renew its session. Agent IDs are operator labels, not secrets: they show up in bunker
handoff metadata, audit lines and URIs. Before this diff there was no cap, so the regression is new.
nmefa then makes it worse by putting a challenge on the bootstrap critical path.

**Fix options:** make challenges stateless (an HMAC over `agent_id‖issued_at‖nonce`, with
single-use enforced by a consumed-set that is only written on successful verify). Or, when an agent's
bucket is full, evict that agent's oldest *unconsumed* challenge instead of refusing. Eviction still
blocks the attacker's own proofs but always lets the newest requester through. Also add a Caddy
`rate_limit` or per-source limit. Bootstrap challenges could also need a token-hash pre-image
(`token_hash` in the query) so that only token holders can draw from the bootstrap bucket.

### M1 — Major: global cap exhaustion through unprovisioned IDs on D-Bus TCP / NIP-5L (d1g76)

- One store is shared by every transport: `signet/src/signetd_main.c:935` is passed in at lines 991
  (bootstrap), 1049 (D-Bus TCP) and 1074 (NIP-5L).
- `signet/src/dbus_tcp.c:160-176` (`GetChallenge`, SASL ANONYMOUS, default `tcp:host=127.0.0.1`) and
  `signet/src/nip5l_transport.c:170-186` (`get_challenge`) only check that `agent_id` is non-empty.
  They do not apply the provisioned-agent check that `/challenge` gained.

**Attack:** any local process that can reach the D-Bus TCP port or the NIP-5L socket loops over
`agent-0..agent-1023` (4 each, or 1,024 distinct IDs) every 30 s. All 1,024 slots stay full, so every
challenge issuance in the daemon fails, including the public `/bootstrap` and `/auth`. If D-Bus TCP
listens on anything wider than loopback, this becomes a remote attack.

From the internet alone, the provisioned check limits this to fleets with at least 256 known agent IDs.
Locally, it is trivial.

**Fix:** apply the same provisioned/fleet check in both transports. Better still, partition the caps by
transport (or give public HTTP its own store), so a local flood cannot starve the internet enrollment path.

### M2 — Major: bootstrap server JSON trees are not wiped (mnr6a claim incomplete; undoes nmefa hygiene)

mnr6a converted `mgmt_protocol.c`, `nip46_server.c`, `signetctl_main.c` and `cli_secret_output.c`.
`bootstrap_server.c` still lacks `secret_json.h`:

- `handle_bootstrap` frees the request parser with plain `g_object_unref(parser)`
  (`bootstrap_server.c:163-298`). That tree holds the **raw bootstrap token** and the signed `auth_event`.
- `json_response` (`bootstrap_server.c:102-111`) builds `{"uri": "bunker://…&secret=<fresh>"}` (line 292)
  and the `/auth` `session_token` (line 417), then frees both with `json_node_unref` and no wipe.
- `send_json` (`bootstrap_server.c:129-138`) hands `resp_json` to MHD with `MHD_RESPMEM_MUST_FREE`.
  libmicrohttpd later calls `free()` on that buffer without wiping it.

nmefa carefully `sodium_memzero`s `connect_secret` and `bunker_uri` (lines 281-297), but the same
secret is copied into all three unwiped places above. The lane's claim ("secret-bearing JSON trees are
wiped on free") is therefore not true for the one HTTP endpoint that mints pairing secrets.

**Fix:** use `g_autoptr(SignetSecretJsonParser)` and secret-aware `json_response`. For responses that
carry secrets, use `MHD_create_response_from_buffer_with_free_callback` with a wiping free.

### M3 — Major: qe8yy regression test is never run

`signet/tests/test_backup_upload.py` (165 lines, a good hermetic S3 fake with truncated, corrupt and
missing faults) has no `add_test` in `signet/tests/CMakeLists.txt` and no `test()` in
`signet/tests/meson.build`. Its only reference is a manual command at `signet/deploy/README.md:322`.
The fix (`signet/deploy/ops.py:297-315`) is correct as written: a fresh download through `aws s3 cp`,
then size and SHA-256 compared before `last_successful_backup` is written at line 316. But nothing
stops it from regressing.

**Fix:** register it as a test that skips when `aws` is missing (for example with `find_program('aws', required: false)`).

### m1 — Minor: consumed challenges keep holding cap slots

`nostr_auth.c:259` marks a challenge `consumed` but leaves it in the table until its TTL ends.
Consumed entries count toward both caps (`nostr_auth.c:99-108`). An agent whose `/auth` fails after
consumption, which happens on any fleet-check failure at `nostr_auth.c:268-296`, or which simply retries
4 times inside 30 s, locks itself out for the rest of the window. Removing the entry on successful
consume, or keeping only a small digest of consumed challenges outside the cap count, avoids this.

### m2 — Minor: a failure after the claim strands the agent

`bootstrap_server.c:265-288`: the token is consumed first (correct, since it closes the claim/rotate
race: losers get 403 and never call reissue). After that, `signet_key_store_reissue_connect_secret`
(line 275) can succeed while `signet_store_bind_bootstrap_token_handoff` fails. The agent's pending
secret has then been rotated to a value nobody received, and the token is burned. The comment admits
this ("deliberately burns the token"). Recovery needs an operator, and no audit event records
which side failed. Logging an audit event on this path, or rolling the reissue and bind into one store
transaction, would make the failure diagnosable.

**TOCTOU check (passes):** `signet_store_consume_bootstrap_token` is `UPDATE … WHERE used_at IS NULL`
with a `changes()` check (`store_tokens.c:105-126`), so exactly one concurrent redeemer reaches
rotation. Rotation re-checks the identity under `ks->mu` (`key_store.c:1376-1383`). Deny/fleet checks
at `bootstrap_server.c:249-261` are not atomic with rotation, but 6dx4o re-checks deny/policy when the
fresh secret is used, so the gap cannot be exploited.

### m3 — Minor (pre-existing, now dead code): plaintext `handoff_secret`

`signet_store_bind_bootstrap_token_handoff` saves the fresh connect secret in plaintext in
`bootstrap_tokens.handoff_secret` (`store_tokens.c:129-150`), and nothing clears it. The connect-time
query at `store.c:2886-2889` (`… AND used_at IS NULL …`) can no longer match, because `/bootstrap`
always consumes the token before binding. Either drop the column write or store a hash.

### m4 — Minor: legacy agents with NULL `agents.pubkey` cannot pair

`store.c` admission reads `SELECT agent_id, pubkey FROM agents`. When `pubkey` is NULL (rows from
before v3.1 that were never backfilled), `signet_nip46_admit_connect` refuses with "agent identity
unavailable" (`nip46_server.c:493-497`). This fails closed, which is correct, but operators get no hint
to run the backfill. Worth a log line or a release note.

**6dx4o verdict:** the fix holds.
- **Persistent store:** resolve, admit, consume and bind all happen inside one `BEGIN IMMEDIATE`, under
  `sqlite3_db_mutex` and `ks->mu` (`key_store.c:1189-1196`, `store.c:2841-3004`).
- **Cache-only:** admission runs before the digest is zeroed and before the binding is installed, all
  under `ks->mu` (`key_store.c:1219-1238`).
- **Callback:** it only takes `ps->mu` in `policy_store.c`, so there is no re-entry into the key store.
- **Policy step:** pairing skips the second policy evaluation (`nip46_server.c:720`). It is the same
  identity and method, so there is no gap.
- **Tests:** the condition-barrier race test and the trigger-injected rollback test
  (`test_client_bindings.c`) really exercise both backends. One gap: the "attempted rebind" comment
  says an existing binding to another agent survives a refused re-pair, but no test asserts it.

### m5 — Minor: library scratch buffers are still unwiped

`nips/nip46/src/core/nip46_msg.c:13-41` wipes tree values and `dump_compact` output. Two kinds of
internal storage are still freed without a wipe:
- Jansson's lexer `strbuffer` (it holds every decoded string token).
- The `json_dumps` growth reallocations.

`secret_json.h` documents the equivalent limit for JSON-GLib; `nip46_msg.c` does not.
`test_msg_wipe.c` checks only the buffers it registers, so it cannot see this. Possible fixes: document
the limit, or (for embedders) install wiping `json_set_alloc_funcs`.

Also note: `wipe_json` wipes values but not object keys. That is fine for the fixed NIP-46 keys, but
it is a trap for reuse elsewhere.

### m6 — Minor: `owner_group` is a label, not a control

`fido_ctaphid.c:657` only calls `getgrnam(owner_group)`. Nothing chowns or chmods the generated hidraw
node; the header leaves that to operators. Today this does not matter: the daemon passes no `authorize`
callback (`signetd_main.c:795-801`), so `start()` always refuses (`fido_ctaphid.c:649`).
`process_ctap2` also refuses MakeCredential and GetAssertion without authorization (line 411).
CTAPHID_MSG (U2F) is not dispatched. Reset, ClientPIN and GetNextAssertion return UNSUPPORTED.
**k2d0c verdict:** fails closed; no bypass found.

### m7 — Minor: the upgrade backup replaces the off-host receipt

`ops.py:364` calls `backup(p, m, upload=False)`, which overwrites `m['last_successful_backup']`
(line 316) with `off_host: False`. After an upgrade, the manifest no longer records the last *verified
off-host* backup. A separate `last_off_host_backup` key would keep both.

### m8 — Minor: test quality

- `test_nostr_auth.c` `test_challenge_periodic_cleanup` blocks in `g_main_context_iteration` until the
  real 5 s source fires. That is a wall-clock wait (the AGENTS.md "sleep-based tests" smell) and adds
  about 5 s to every run. Injecting the interval or the source would avoid it.
- `test_bootstrap_security.c` tests replay and fresh-secret behaviour only in sequence. No test
  redeems one token concurrently to exercise the claim-before-rotate ordering the commit is built on.
- `test_challenge_limits` checks the caps but not the abuse case in B1 (an attacker's 4 challenges
  blocking an honest requester).

---

## Per-claim verdicts

| Claim | Verdict |
|-------|---------|
| **d1g76:** caps 1,024 / 4, 30 s expiry, production cleanup | Implemented as described. Expiry is `>=` TTL, and a clock rollback invalidates outstanding challenges. Cleanup is a 5 s GLib source with a refcounted, dispatch-safe teardown. **But the refuse-never-evict design turns the caps into a DoS primitive (B1, M1).** |
| **nmefa:** token-bound signed challenge; fresh single-use secret; claim before rotate | Correct. Purpose `signet-bootstrap`, agent, pubkey and `token` = SHA-256(raw) are all checked before the challenge is consumed. The claim is atomic, and a missing or malformed `auth_event` fails closed. Availability depends on B1; secret hygiene leaks per M2. |
| **6dx4o:** atomic deny/policy before consume/bind, both stores | Holds (see m4 notes). |
| **mnr6a:** secret JSON trees and NIP-46 params wiped | Holds for the converted files, and deep copies prevent wiping borrowed RPC IDs. **Incomplete for `bootstrap_server.c` (M2)**, with library scratch limits (m5). |
| **k2d0c:** CTAP refused without owner group and consent hook | Holds; fails closed (m6 is a documentation-level control). |
| **qe8yy:** receipt only after size and SHA-256 read-back match | Code holds; the receipt is not written on any failure path, and the temp read-back dir is cleaned up. **The test is not wired into CI (M3).** |

## Recommendations (in priority order)

1. Fix B1 before deploying the bootstrap profile publicly: evict the agent's own oldest unconsumed
   challenge (or use stateless HMAC challenges), and rate-limit `/challenge` at Caddy.
2. Add the provisioned-agent check to D-Bus TCP and NIP-5L, or give each transport its own challenge budget (M1).
3. Convert `bootstrap_server.c` to `secret_json` helpers and a wiping MHD free callback (M2).
4. Register `test_backup_upload.py` with an `aws`-optional skip (M3).
5. Clean up the minor items as follow-up beads.
