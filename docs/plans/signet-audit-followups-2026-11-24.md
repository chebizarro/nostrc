# Signet production-readiness follow-ups: Plan

Source: production-readiness audit of `signet/` (2026-11-23). The four fixes from that audit
landed as PRs #35–#38 (nostrc-vl9xt, -vhzq1, -fpbvg, -10knm, all closed). This plan covers the six
findings that were filed rather than fixed. Each bead holds the verified evidence; read it with
`bd show <id>`.

Working rules for every item: one `task/<name>` branch per bead, cut from current `master`.
Add a regression test that fails before the fix, exercises the production entry point, and is
registered in **both** `signet/tests/CMakeLists.txt` and `signet/tests/meson.build`. Push the branch
and open a PR against `master` ending `Closes <bead>`; the merge bot lands it. Do not merge yourself.
Signet `0.10.0` is unreleased: fold PATCH/MINOR changes into it with no version bump. State the
decision in the commit and the bead. Add a `signet/RELEASE_NOTES.md` line only for operator-visible
behaviour changes (items B and C).

Build recipe that worked in worktrees: `git -c protocol.file.allow=always submodule update --init
--reference <main-checkout>/third_party/<m> third_party/<m>` for `nostrdb` and `nsync`, then
`cmake -S . -B build-audit -G Ninja -DCMAKE_BUILD_TYPE=Debug -DSIGNET_ENABLE=ON
-DSIGNET_ENABLE_PASSKEYS=ON -DSIGNET_USE_SQLCIPHER=ON` and `ninja -C build-audit <test target>`.

## Work items

### A. nostrc-mby40 — validate agent_id; stop printf-building JSON  (P2, pair)
- **Evidence:** `signet/src/mgmt_protocol.c:290-309` only checks that `agent_id` is non-empty.
  Result JSON is built with `%s` (e.g. `:2103`, `:2107`, plus the other `result = g_strdup_printf("{...`
  builders). `bunker_uri` is escaped with `g_strescape` (`:2102`), which is not JSON escaping.
  `signet_nip46_publish_cas_audit` (`signet/src/nip46_server.c:~206`) interpolates `agent_id` into
  relay-published content. NIP-46 `get_relays` (`nip46_server.c`, `"get_relays"` branch) does the same
  with relay URLs.
- **Goal:** one shared `agent_id` validator, applied where IDs are minted (provision / adopt / restore,
  mgmt parse). Every reply and audit body listed above is built with JSON-GLib (follow the
  `nip5l_json_object` / `signet_nip46_relay_list_json` patterns already on master). Existing stored IDs
  that fail the new charset must still be readable, listable and revocable: validate on creation,
  escape on output.
- **Done when:** a test provisions with a malicious `agent_id` (quote, backslash, control char) and the
  request is refused. Output tests parse every touched reply as JSON. No `%s`-into-JSON remains in
  `mgmt_protocol.c` result builders or `nip46_server.c`.
- **Key files:** `mgmt_protocol.c`, `nip46_server.c`, `key_store.c` (provision/adopt entry), tests.
- **Deps:** none. **Size:** large.

### B. nostrc-y0q09 — D-Bus TCP bind host and secrets over plaintext TCP  (P2, pair)
- **Evidence:** `signet/src/signetd_main.c:~1044` hardcodes `tcp:host=0.0.0.0`; the transport default is
  `127.0.0.1` (`dbus_tcp.c:357`). Credentials methods `GetSession` / `GetToken` are dispatched in
  `dbus_common.c:~613-615` for both transports. README.md:49 describes TCP as "for LAN agents".
- **Decided approach:** add a `[dbus] tcp_host` option (env override alongside `SIGNET_DBUS_TCP_PORT`)
  with default `127.0.0.1`, replacing the hardcoded `0.0.0.0`. The default is breaking for LAN users;
  call it out in RELEASE_NOTES. Refuse secret-returning Credentials methods over the TCP transport by
  default, with a distinct D-Bus error. An explicit `[dbus] tcp_allow_credentials = true` opts back in
  and logs a startup warning. Signing and auth stay available over TCP. Update `signet.conf.example`,
  README and any config-reload docs.
- **Done when:** tests show the default listener is loopback, a configured host is honoured, and
  `GetToken`/`GetSession` over TCP are refused by default and allowed only with the opt-in. The Unix
  transport is unchanged.
- **Key files:** `signet_config.c/.h`, `signetd_main.c` (8e block), `dbus_tcp.c`, `dbus_common.c`, docs.
- **Deps:** none. **Size:** medium.

### C. nostrc-bdn94 + nostrc-gl3mr — dead reconnect option; lease pruning  (P3, engineer, two branches)
- **bdn94 evidence:** parsed at `signet_config.c:240,324-325`, copied on reload at `config_reload.c:451`,
  documented in `signet.conf.example:77` and `README.md:270`; never read. libnostr exposes only
  `nostr_relay_set_auto_reconnect(bool)` (`libnostr/include/nostr-relay.h:377`), with no base interval.
  **Decided:** deprecate. Keep accepting the key, log a one-time "ignored; reconnect uses libnostr
  backoff" warning at load, and remove it from docs and the live-reload list. Do not change libnostr.
- **gl3mr evidence:** `signet_store_cleanup_expired_leases` (`store_leases.c:281`) is called only from
  `tests/test_store.c`. The daemon tick `signetd_health_tick` runs every 250 ms (`signetd_main.c:351`,
  `:1223`). **Decided:** prune from that tick at most once per hour, with a retention cutoff (e.g. expired
  for more than 24 h) so recently expired leases stay auditable. Log the count when non-zero.
- **Done when:** separate PRs. Config test: the key is accepted, has no effect, and warns. Lease test:
  the daemon's prune path deletes old expired rows and keeps active and recent ones.
- **Key files:** `signet_config.c`, `config_reload.c`, `config_reload.h`, docs; `signetd_main.c`,
  `store_leases.c`.
- **Deps:** after B (shares `signet_config.c` / `signetd_main.c`). **Size:** small each.

### D. nostrc-qp6s0 — exported functions with no production caller  (P3, pair)
- **List (verified 2026-11-23):** `signet_policy_store_put/delete` (stubs, `policy_store.c:1071-1090`);
  `signet_key_store_validate_connect_secret`, `signet_key_store_consume_connect_secret`,
  `signet_key_store_load_agent_key`, `signet_key_store_crypt_nip44`; `signet_store_bind_client`;
  `signet_revoke_agent_normal` (`revocation.c:263`); `signet_deny_list_add/remove`
  (`revocation.c:117-128`); `signet_relay_pool_subscribe_kinds`; `signet_session_broker_get`;
  `signet_bootstrap_receive/send_ack/needs_reissue` (`bootstrap_delivery.c`);
  `signet_audit_logger_install_sighup_handler/reopen` (the daemon uses `request_reopen`).
- **Goal:** for each, re-verify that there is no caller anywhere in the repo, `sdks/` and `tools/`
  included. Then either wire in the intended caller or delete the function with its header entry.
  Tests that only exercised a deleted path are removed, or migrated to the production equivalent
  (e.g. `admit_connect`) when they carry coverage production still needs. Never just drop coverage
  of a live path. Record the per-function decision in the bead.
- **Done when:** each function is wired or deleted. The signet build and the affected tests pass on
  both runners.
- **Key files:** listed above, their headers, `signet/tests/*`.
- **Deps:** after A (both touch `key_store.c`). **Size:** large.

### E. nostrc-wuiy1 — wipe NIP-5L plaintext  (P3, engineer)
- **Evidence:** `signet/src/nip5l_transport.c`. The crypto result is freed with `g_free(result)` in the
  `nip04/nip44` branch, and the reply string with `g_free(resp)` in `nip5l_client_thread`; neither is
  wiped. The NIP-46 cleanup in `nip46_server.c` wipes both. PRs #36/#37 (merged) already moved
  reply building to `secret_json` helpers.
- **Goal:** wipe these buffers with `signet_secret_gfree` (`secret_json.h`).
- **Done when:** a test uses the `signet_secret_json_set_wipe_hook` pattern (see
  `tests/test_secret_json.c`) to prove the decrypt result and reply buffers are wiped.
- **Key files:** `nip5l_transport.c`, a test. **Deps:** none. **Size:** small.

## Progress
- [x] A nostrc-mby40: PR #46 (d3f4f5735), at the gate. Validator `signet/src/agent_id.h` ([A-Za-z0-9._-]{1,64}) applies to provision/adopt/restore and mgmt minting ops only; re-provisioning an existing legacy ID outside the alphabet is now refused (reissue_connect still serves it).
- [x] B nostrc-y0q09: PR #45 (431196254), at the gate. Opt-in is transport-only; stock signetd has no grant path for credential capabilities, filed as nostrc-85wld.
- [x] C1 nostrc-bdn94: PR #47 (2aeb3a17e), at the gate
- [x] C2 nostrc-gl3mr: PR #48 (c022c10a8), at the gate. The prune also refuses to run inside another caller's open transaction on the shared connection (store_leases.c).
- [x] D nostrc-qp6s0: PR #49 (f3da31bf7), at the gate. Removed 14 functions incl. signet_revoke_agent_normal (no fleet-removal path; README.md:43 corrected). Kept bootstrap receive/ACK/needs_reissue (documented deferred, README.md:79) and the session broker (gap filed as nostrc-28dei).
- [x] E nostrc-wuiy1: PR #44 (0366562c6), at the gate

Waves: A, B, E in parallel → C (after B), D (after A).

## Follow-ups filed during execution
- nostrc-85wld: stock signetd has no grant path for credential.get_token / get_session.
- nostrc-28dei: D-Bus GetSession mints a local token; the session broker's service exchange is unwired.
- nostrc-qxcu9: FipsdNativeBurstTest failure on the macOS optimized FIPS job (PR #45 CI; unrelated to signet).
