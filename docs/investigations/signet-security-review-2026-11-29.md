# Investigation: Static Security Review — signet + libnostr + nostr-gobject + nips

## Summary

Static application-security review of the signet signer daemon and its in-repo dependencies (libnostr, nostr-gobject, nips) at checkout `3ff50b762`, covering memory safety, integer/type safety, string/format handling, resource/state management, concurrency, and logic/crypto.

**Result: 26 confirmed findings + 2 suspected. No Critical or remotely-exploitable High confirmed.** The most consequential issues are: local author-ban poisoning by unauthenticated relay input (LN-01), a JSON canonicalization mismatch via decoded NUL (LN-02), pre-authentication quadratic tag serialization (LN-13, found in oracle synthesis), stale-session signing with a replacement key after identity rotation (SG-01), three unauthenticated resource-exhaustion surfaces in signet's TCP/NIP-46/challenge paths (SG-02..04), a use-after-free in the GObject relay watcher (GOBJ-01) and async publish path (GOBJ-02/03), and systematic missing secret zeroization across all four components (SG-05, LN-10, GOBJ-05).

All findings are static analysis: no builds, tests, fuzzing, or exploit reproduction were performed. CONFIRMED = defect and entry path traced in source; reachability prerequisites are stated per finding.

## Scope
Static application-security review (memory safety, integer/type safety, string/formatting,
resource/state management, concurrency, logic/crypto) of:

- `signet/` (~57k LOC C; signer daemon/app)
- `libnostr/` (~33k LOC C; core nostr library)
- `nostr-gobject/` (~49k LOC C; GObject bindings)
- `nips/` (~85k LOC C; NIP implementations)

Out of scope: other repo components (gnostr, grotto, libhanami, marmot, third_party vendored code).

## Background / Prior Research

From a survey of prior audit docs (explore agent, partial):

| Source | Component | Class | Status |
|---|---|---|---|
| docs/audits/nostr-protocol-audit-2026-04-29.md F02/F07 | nips/nip42 | Structurally invalid AUTH event (missing sig); incomplete auth flow | Left open |
| same, F11-F12 | nips/nip47 (nwc_client.c, nwc_envelope.c) | No response subscription; unsigned requests | Left open |
| same, F38/F47 | nips/nip47 tests, nip42 example | Missing relay integration coverage; wrong URL scheme in example | Left open |
| docs/CONTENT_SAFETY_AUDIT.md V1 | nostr-gtk (out of scope) | Unescaped relay strings in Pango markup | Fixed |
| docs/GLIB_MEMORY_AUDIT.md | nostr-gobject/src | Memory-management review | No must-fix bugs found |

Note: GLIB_MEMORY_AUDIT predates current code; its clean verdict is not evidence current nostr-gobject is safe. Prior nip42/nip47 findings are protocol-correctness issues; this review re-checks nip42 for memory-safety/input-handling flaws independently.

## Investigator Findings: signet app
<!-- Pair investigator A appends here. -->

Static review of `signet/src/*.c` and relevant `signet/include/` interfaces at `3ff50b762`. **CONFIRMED** means the source establishes the behavior and the stated entry path, subject to the listed configuration prerequisites. **SUSPECTED** means a deployment prerequisite was not established. C snippets are proposed changes, not applied or compiled. No builds, tests, device access, relay traffic, or exploit reproduction were performed.

**End-to-end input trace.** This D-Bus route does not enter `mgmt_protocol.c`: `signet_tcp_handle_auth` (`dbus_tcp.c:151–224`) takes the GVariant challenge/auth parameters and calls the signed challenge verifier; `signet_auth_verify_bound` checks the signature, purpose, challenge/agent binding and fleet identity (`nostr_auth.c:184–312`). `signet_tcp_handle_method` passes the authenticated agent ID and untrusted `SignEvent` parameters to `signet_dbus_dispatch_authenticated` (`dbus_tcp.c:230–284`, `dbus_common.c:665–700`). `handle_sign_event` parses the event and calls `signet_key_store_with_signing_key` (`dbus_common.c:103–119`, `key_store.c:344–360`). On the persistent route, `signet_store_writer_sign` checks the writer fence, loads the current agent record, invokes the signing callback, and clears the decrypted record (`store.c:3208–3232`). Separately, relay management traffic goes through the signature-checking relay bridge and `signet_mgmt_handler_handle_request_ex`, which checks provisioner authority or the op-specific exceptions before execution (`relay_pool.c:125–171`, `signetd_main.c:551–567`, `mgmt_protocol.c:1897–2040`). No dependency internals were reviewed.

### SG-01 — CONFIRMED · Medium · CWE-613: TCP authentication survives identity-key rotation

**Location:** `signet/src/dbus_tcp.c:210–219, 243–283` (`signet_tcp_handle_auth`, `signet_tcp_handle_method`); `signet/src/dbus_common.c:95–119` (`sign_dbus_event`, `handle_sign_event`).

**Root cause:** Authentication records the proven pubkey, but subsequent dispatch uses only `agent_id`. Management rotation replaces the key for the same ID without invalidating TCP connection state (`mgmt_protocol.c:2462–2484`, `key_store.c:1444–1458`). A client that authenticated before the rotation and keeps that connection can still submit a `SignEvent` afterward. For an unfenced agent with signing permission and rate budget, the store loads the **replacement** key, and the callback signs without checking that it matches the key proved by the session. Fenced identities still reject D-Bus signing's `NULL` writer client. This is not an initial unauthenticated sign path.

**Remediation:** Bind TCP authorization to the proved identity generation for every privileged operation. For signing, check against the actual key inside the custody callback, not a lookup before acquiring custody. Copy the auth pubkey alongside `agent_id` under `ds->mu`, propagate it to shared dispatch, and require it for the TCP route. Example signing callback replacement (Unix authorization remains separate):

```c
typedef struct {
  NostrEvent *event;
  const char *authenticated_pubkey;
  bool require_pubkey_binding;
} DbusSignWork;

static int sign_dbus_event(const uint8_t sk[32], void *data) {
  const DbusSignWork *work = data;
  char sk_hex[65];
  bytes_to_hex(sk, 32, sk_hex);
  int rc = -1;
  if (!work->require_pubkey_binding) {
    rc = nostr_event_sign(work->event, sk_hex);
  } else if (work->authenticated_pubkey) {
    char *current = nostr_key_get_public(sk_hex);
    if (current && g_ascii_strcasecmp(current, work->authenticated_pubkey) == 0)
      rc = nostr_event_sign(work->event, sk_hex);
    free(current);
  }
  sodium_memzero(sk_hex, sizeof(sk_hex));
  return rc;
}
```

### SG-02 — CONFIRMED · Medium · CWE-770: unpaired relay senders consume the signing replay budget

**Location:** `signet/src/nip46_server.c:571–603` (`signet_nip46_server_handle_event`); `signet/src/replay_cache.c:219–233` (`signet_replay_check_and_mark_scoped`).

**Root cause:** `signet_pool_event_middleware` verifies the outer event signature, which proves ownership of the sending key but not pairing. A relay-delivered NIP-46 envelope that meets the cache's freshness checks consumes a replay slot before decryption, request parsing, or binding lookup. The per-sender quota does not protect the shared global budget from unrelated signing identities. The daemon sets `refuse_when_full` (`signetd_main.c:684–692`); when capacity is held by unpaired senders, valid requests are refused until entries expire. Reachability requires that an enabled relay feed deliver the events; relay admission controls were not verified. This is availability loss, not a replay bypass.

**Remediation:** Allocate independent hard-capped replay budgets for bound clients and pairing/admission. Never let unpaired traffic fill the bound cache. Check prior marks across admission classes so a successful pairing does not make its original event fresh again, and require a successful mark before executing any side effect, including consuming a pairing secret. Example at the replay gate after introducing independent caches and classifying by active binding (only a successful lookup counts; lookup errors deny):

```c
SignetReplayCache *budget = has_active_binding ? s->bound_replay
                                              : s->unpaired_replay;
if (!budget) return false;
SignetReplayResult rr = signet_replay_check_and_mark_scoped(
    budget, client_pubkey_hex, event_id_hex, created_at, now);
```

### SG-03 — CONFIRMED · Medium · CWE-770: anonymous TCP peers are retained without a Signet admission bound

**Location:** `signet/src/dbus_tcp.c:315–365, 414–428` (`signet_tcp_on_new_connection`, `signet_dbus_tcp_server_start`).

**Root cause:** GDBus allows anonymous authentication. Each accepted peer is registered and retained in `conn_states` before Signet authentication, with no application connection count or pre-authentication lifetime limit. `signet_tcp_on_closed` removes the record after disconnect; a connected idle peer need not invoke any application method. On an enabled TCP listener, a peer population can exhaust descriptors or memory without proving a fleet identity. Default loopback limits who can reach the listener; it is not a resource bound. This finding concerns admitted connections, not GDBus's pre-admission handshake implementation.

**Remediation:** Enforce a hard cap before object registration, include a short unauthenticated deadline, and use separate authenticated and pending budgets. Example reservation under the existing mutex, moving retention to the start of `signet_tcp_on_new_connection`; remove the old insertion and undo the reservation on admission failure:

```c
g_mutex_lock(&ds->mu);
if (g_hash_table_size(ds->conn_states) >= SIGNET_TCP_MAX_CONNECTIONS) {
  g_mutex_unlock(&ds->mu);
  return FALSE;
}
TcpConnState *state = g_new0(TcpConnState, 1);
g_hash_table_insert(ds->conn_states, g_object_ref(connection), state);
g_signal_connect(connection, "closed", G_CALLBACK(signet_tcp_on_closed), ds);
g_mutex_unlock(&ds->mu);
/* Register objects only after reserving a slot; close expired pending peers. */
```

### SG-04 — CONFIRMED · Medium · CWE-400: new unauthenticated challenges invalidate outstanding proofs

**Location:** `signet/src/nostr_auth.c:94–122, 251–273` (`signet_challenge_issue`, `signet_auth_verify_bound`); `signet/src/dbus_tcp.c:162–190` and `signet/src/bootstrap_server.c:319–341` (challenge entrypoints).

**Root cause:** The caller can request a challenge for a known provisioned agent before proving its identity. Issuing at the per-agent limit evicts that agent's oldest live challenge; issuing at the global limit can evict another agent's challenge. The verifier then treats a correctly signed response to the removed challenge as a mismatch. An enabled, reachable TCP listener or HTTP bootstrap endpoint (including any configured trusted-proxy requirement) is sufficient. This is not signature forgery; the cap bounds memory but does not preserve live proofs.

**Remediation:** Prune stale entries, then reject at capacity instead of evicting live proofs. Couple this with independently bounded/rate-limited issuance per connection or trusted requester so simply filling the quota does not become the replacement denial. Under the existing `cs->mu`, replace the live-eviction block:

```c
if (per_agent >= SIGNET_CHALLENGE_MAX_PER_AGENT ||
    g_hash_table_size(cs->challenges) >= SIGNET_CHALLENGE_MAX_TOTAL) {
  g_mutex_unlock(&cs->mu);
  return NULL;
}
```

### SG-05 — CONFIRMED · Low · CWE-244: bootstrap handoff leaves plaintext pairing material in freed heap

**Location:** `signet/src/bootstrap_delivery.c:32–60` (`signet_bootstrap_send`); `signet/src/mgmt_protocol.c:2188–2219` (provision-agent delivery branch).

**Root cause:** An authorized management request with delivery enabled creates a bunker URI containing pairing material. The management caller already wipes the URI, but `signet_bootstrap_send` builds another plaintext copy containing `bunker_uri` (or `token` for the generic API) and releases that copy with plain `g_free` after wrapping, including on wrap failure. The finding is residual process memory; disclosure requires separate memory access or a diagnostic dump, not just relay access. Process memory locking does not erase released heap data.

**Remediation:** Wipe the owned plaintext after the wrapper returns. This does not assert that dependency-owned copies are wiped.

```c
#include <sodium.h>
/* In signet_bootstrap_send, after nostr_nip17_wrap_dm returns: */
sodium_memzero(content, strlen(content));
g_free(content);
```

### SG-06 — CONFIRMED · Low · CWE-195: negative replay settings become large unsigned limits

**Location:** `signet/src/signet_config.c:378–384, 644–665` (`signet_config_load_keyfile`, `signet_config_load`); `signet/src/replay_cache.c:89–103` (`signet_replay_cache_new`).

**Root cause:** The configuration loader casts signed INI integers directly to `size_t` or `uint32_t`. Negative `max_entries` can turn the intended cap into a practically unreachable limit; negative TTL/skew become large positive values. The constructor rejects only zero capacity, and its unsigned `2u * skew_seconds` floor computation can wrap. Triggering this requires control of local configuration or a misconfiguration; remote traffic can then consume resources under the enlarged limits, but cannot set the limits via this path.

**Remediation:** Validate each configured value before assignment; reject parse errors and out-of-policy ranges. Validate the constructor independently for direct callers. Example for `max_entries` in a status-returning keyfile loader (propagate the failure through `signet_config_load`); use explicit operational maxima for all three fields:

```c
if (g_key_file_has_key(kf, "replay", "max_entries", NULL)) {
  GError *err = NULL;
  gint n = g_key_file_get_integer(kf, "replay", "max_entries", &err);
  if (err || n < 1 || n > SIGNET_REPLAY_MAX_ENTRIES_LIMIT) {
    g_clear_error(&err);
    return -1;
  }
  cfg->replay_max_entries = (size_t)n;
}
/* In signet_replay_cache_new, before computing the TTL floor: */
if (cfg->skew_seconds > UINT32_MAX / 2u) return NULL;
```

### SG-07 — SUSPECTED · Low · CWE-400: abandoned CTAP-HID fragments can indefinitely occupy channel slots

**Location:** `signet/src/fido_ctaphid.c:182–198, 470–513` (`find_channel`, `clear_channel`, `process_frame`); Linux ingress at `fido_ctaphid.c:617–643` (`uhid_io_cb`).

**Root cause:** A fragmented initial report reserves a bounded slot and buffer. `find_channel` only considers inactive slots free; there is no age check, and incomplete transactions retain their slots without completion, cancellation, or bad sequence. Admission happens before ceremony authorization. **Assumption:** A Linux consumer supplies the required owner group and authorization callback and permits an untrusted local principal to submit HID reports. The stock daemon's configuration shown at `signetd_main.c:809–820` supplies neither, while `signet_fido_ctaphid_start` refuses such a configuration (`fido_ctaphid.c:645–654`). No live stock-daemon impact is established.

**Remediation:** Keep the existing size/slot limits and expire incomplete reassembly using a monotonic deadline. Example additions to `ChannelState` and `process_frame`; set a fixed deadline on initial-fragment acceptance (not on every continuation), sweep before slot lookup, and clear slots on device stop:

```c
/* ChannelState: gint64 fragment_deadline_us; */
gint64 now_us = g_get_monotonic_time();
for (size_t i = 0; i < SIGNET_CTAPHID_MAX_CHANNELS; ++i) {
  ChannelState *slot = &dev->channels[i];
  if (slot->active && now_us >= slot->fragment_deadline_us)
    clear_channel(slot);
}
/* After successfully reserving a slot for an initial fragment: */
ch->fragment_deadline_us = now_us + SIGNET_CTAPHID_FRAGMENT_TIMEOUT_US;
```

**Other checks and limits.** Direct unsafe string/process API matches were screened across the 44 top-level C files: the direct `sprintf` matches were byte-to-hex loops, and the unchecked key-store `sscanf` sites consumed generated private-key hex rather than network text. No direct `strcpy`, `strcat`, `gets`, `system`, `popen`, or POSIX `exec*` call matched. The raw-read inventory was separated from GDBus, libmicrohttpd, and relay callbacks that own wire framing. Signet's HID path checks report size, caps total reassembly, and bounds each copy; CBOR checks full-input consumption, integer width/value, and selected decoded lengths. Container limits after `cbor_load` do not prove decoder-internal allocation bounds. The sampled persistent custody path wipes decrypted key records and uses `sodium_memzero` for temporary hex; `memory_hardening.c` is page-locking policy, not an erasure mechanism. Store migration deliberately retains a private plaintext recovery copy; actual deployment file modes, dependency behavior, allocator fault paths, and concurrency schedules were not verified. These are targeted checks, not a clean bill of health for paths without findings.

## Investigator Findings: libnostr + nips
<!-- Pair investigator B appends here. -->

Static review of `libnostr/` and `nips/` at checkout HEAD `3ff50b762`. **CONFIRMED** means the defect and its stated entry path are traceable in source; **SUSPECTED** identifies a missing caller or deployment assumption. C excerpts are proposed changes, not compiled patches. No build, tests, live relay traffic, fault injection, or exploit reproduction was performed.

### LN-01 — CONFIRMED · Medium · CWE-345: invalid events can poison the local author ban

**Location:** `libnostr/src/relay.c:1735–1777` (`message_loop`), `:105–148` (`invalidsig_get_or_add`, `nostr_invalidsig_is_banned`, `nostr_invalidsig_record_fail`).

**Root cause and reachability:** A received `EVENT` for an active subscription is checked against a ban keyed by its *claimed* pubkey before full validation. Any validation failure increments that same key's failure count, even when verification never established that the author controlled the key. The threshold then suppresses genuine events by that author on this client's relay instance. The cache also copies arbitrarily long invalid pubkey strings within the event-size limit, so the entry-count cap is not a useful byte budget. This is local denial of service, not a relay-wide ban or signature forgery. The optimized receive code contains the same attribution pattern (`relay_optimized.c:227–278`); its production selection was not established.

**Remediation:** Remove author-ban lookup and accounting from network EVENT validation (including the optimized result path if enabled). Keep invalid-frame accounting per connection; if deduplication is necessary, use a bounded negative cache for the invalid input itself, not claimed author or declared event ID. Keep the existing subscription ownership and normal success branch.

```c
if (validation_status != NOSTR_EVENT_VALIDATION_OK) {
    nostr_metric_counter_add("event_validation_rejected", 1);
    nostr_subscription_unref(subscription);
    break; /* envelope still owns the event */
}
```

### LN-02 — CONFIRMED · Medium · CWE-158: decoded NUL changes the signed event's meaning

**Location:** `libnostr/src/nostr_json_parse.c:53–176` (`nostr_json_parse_string`), `libnostr/src/event.c:220–305` (`nostr_event_deserialize_compact_impl`), `:28–48` (`nostr_event_serialize_nip01_array`), `:606–661` (`event_validate_internal`).

**Root cause and reachability:** The Unicode escape decoder can store a zero byte inside a JSON string, but the API returns a C string with no decoded length. Event properties and tag entries are subsequently consumed as C strings; the canonical serializer therefore authenticates the prefix, not the complete decoded field. The relay reaches this path through `nostr_envelope_deserialize_compact` → `nostr_event_deserialize_signed` → `nostr_event_validate`; the same string helper supplies control labels and identifiers. This is a wire/canonicalization mismatch, not arbitrary signature forgery. The current API cannot preserve U+0000 faithfully; supporting it would require length-aware storage and canonicalization throughout.

**Remediation:** Until strings are length-aware, reject unrepresentable decoded NUL before encoding. Also reject unescaped control bytes in both the fast scan and the literal arm of the slow path; do not reject legitimate escaped non-NUL controls.

```c
/* Inside the Unicode escape arm, after surrogate handling. */
if (cp == 0) {
    free(buf);
    return NULL;
}
```

### LN-03 — CONFIRMED · Low · CWE-158: the receive path silently truncates at raw NUL

**Location:** `libnostr/src/connection.c:223–322` (`websocket_callback`), `:1722–1754` (`nostr_connection_read_message`); `libnostr/src/relay.c:1656–1699` (`message_loop`).

**Root cause and reachability:** The WebSocket callback queues a copy with its byte length, but the reader uses `strncpy` and the relay passes only a C string to `nostr_envelope_parse`. A relay message delivered with an embedded raw zero loses everything from that byte onward, so a valid prefix can be parsed even though the complete WebSocket message is not valid JSON. The optimized loop also uses the same reader and then `strlen` (`relay_optimized.c:597–625`). The current buffer-size check prevents an OOB write in the reader; this is an input-integrity defect, distinct from decoded escapes in LN-02.

**Remediation:** Reject embedded raw NUL at the common ingress, after complete reassembly and before allocating or enqueuing a message. On rejection, close rather than parsing a partial message.

```c
/* At queue_message, before allocating WebSocketMessage. */
if (len != 0 && memchr(in, '\0', len) != NULL) {
    priv->rx_reassembly_len = 0;
    lws_close_reason(wsi, LWS_CLOSE_STATUS_INVALID_PAYLOAD, NULL, 0);
    priv_unref(priv);
    return -1;
}
```

### LN-04 — CONFIRMED · Medium · CWE-476 / CWE-401: tag serialization crashes or leaks under allocation failure

**Location:** `libnostr/src/tag.c:177–226` (`nostr_tag_to_json`), `:319–365` (`nostr_tags_to_json`); `libnostr/src/event.c:28–48` (`nostr_event_serialize_nip01_array`); `libnostr/src/utils.c:132–139` (`nostr_escape_string`).

**Root cause and reachability:** The inner serializer calls `strlen` on a failed string escape; the outer serializer calls `strlen` on a failed inner serialization. Both overwrite their sole live buffer pointer with the result of `realloc`. Incoming structurally valid tagged events reach canonical serialization during relay validation, before signature verification succeeds. The crash/leak requires allocation failure; an ordinary frame alone is not a proven crash. Separately, `event.c:329–330` transfers a parsed tag through a `void` append that silently fails on growth OOM (`tag.c:381–394`), leaking the tag and producing an incomplete parsed event. A parser must not treat partial growth as success.

**Remediation:** Apply the checks in both serializer loops (`part` is `escaped` or `tag_json`; include delimiter, quotes where applicable, closing bracket, and NUL in `overhead`). Make parsed-tag and parsed-string append operations return success; on failure free the untransferred object, discard the partial collection, and fail parsing.

```c
if (!part) { free(buffer); return NULL; }
size_t part_len = strlen(part);
if (len > SIZE_MAX - overhead || part_len > SIZE_MAX - overhead - len) {
    free(part); free(buffer); return NULL;
}
size_t need = len + part_len + overhead;
if (need > capacity) {
    size_t next = capacity <= SIZE_MAX / 2 ? capacity * 2 : need;
    if (next < need) next = need;
    char *tmp = realloc(buffer, next);
    if (!tmp) { free(part); free(buffer); return NULL; }
    buffer = tmp;
    capacity = next;
}
```

### LN-05 — CONFIRMED · Medium · CWE-476: Bech32 decoding dereferences unchecked allocation results

**Location:** `nips/nip19/src/bech32.c:25–45` (`hrp_expand`, `verify_checksum`), `:88–154` (`nostr_b32_decode`), `:172–187` (`nostr_b32_to_8bit`).

**Root cause and reachability:** Parsing attacker-controlled text allocates an HRP, data vector, checksum workspace, payload copy, and decoded byte vector without checking allocation success. Some allocations precede checksum verification. The NIP-19 TLV public decoders call this pipeline (`tlv.c:209–218`); NIP-49 import also goes through it (`nip49_bech.c:19–33`). Failure is target-memory dependent. The encode path has analogous unchecked allocations; direct encoder callers also need size and symbol-range validation.

**Remediation:** Bound the text length before checksum work, with type-specific limits where known; propagate allocation and arithmetic failures through all helpers. For example, after changing `hrp_expand` to return `int` and reject `hlen > (SIZE_MAX - 1) / 2` or a NULL allocation:

```c
uint8_t *exp = NULL;
size_t exp_len = 0;
if (hrp_expand(hrp, &exp, &exp_len) != 0) return -1;
if (data_len > SIZE_MAX - exp_len) { free(exp); return -1; }
size_t n = exp_len + data_len;
uint8_t *vals = malloc(n);
if (!vals) { free(exp); return -1; }
memcpy(vals, exp, exp_len);
memcpy(vals + exp_len, data, data_len);
int rc = polymod(vals, n) == 1 ? 0 : -1;
free(vals);
free(exp);
return rc;
```

Likewise fail on NULL `hrp`, `data`, and `payload` before touching them, freeing prior allocations; guard `in5_len > SIZE_MAX / 5` and check `out` before expanding symbols. Do not publish output pointers until success.

### LN-06 — CONFIRMED · Low · CWE-362: reverse Bech32 lookup is published before initialization

**Location:** `nips/nip19/src/bech32.c:58–62` (`ensure_rev_table`), `:88–91`, `:140–144` (`nostr_b32_decode`).

**Root cause and reachability:** Any two threads concurrently entering the public decoder can race during their first calls. A plain static flag becomes true before the table is populated, with no synchronization. Another caller can consume a partial table or race with its writes; alphabet validation is nondeterministic. No deployed first-call concurrency was measured.

**Remediation:** Remove the shared mutable table and the initialization call. Replace the table lookup with an immutable mapping (the following small lookup suffices; make `CHARSET` a `static const char[]`).

```c
static int lookup_symbol(unsigned char c) {
    if (c < 33 || c > 126) return -1;
    const char *p = strchr(CHARSET, tolower(c));
    return p ? (int)(p - CHARSET) : -1;
}
```

### LN-07 — CONFIRMED · Low · CWE-20 / CWE-758: malformed TLV is accepted and kind parsing uses a signed shift

**Location:** `nips/nip19/src/tlv.c:59–87` (`nostr_nip19_decode_nevent`), `:123–147` (`nostr_nip19_decode_naddr`), `:177–190` (`nostr_nip19_decode_nrelay`), `:254–285` (`nostr_nip19_decode_nprofile`).

**Root cause and reachability:** Public decoders accept checksummed untrusted input. Each TLV loop bounds the value before use, so a truncated value is not a confirmed OOB read. However, a dangling one-byte header is ignored; `nevent` and `nprofile` can succeed without their required event ID or pubkey, and `nrelay` can succeed with no relay. In `nevent`/`naddr`, the most significant kind byte promotes to `int` before shifting, allowing undefined signed shifts on common 32-bit `int` builds. TLV text returned as a C string can also silently lose data after an embedded NUL.

**Remediation:** Use the same remaining-byte checks in all four loops. Before returning success require `i == tlv_len` and the respective required fields/count, preserving zero-length `naddr` identifiers. For string fields reject `memchr(v, '\0', l)` before copying; for kind, check the representable range before conversion (include `<limits.h>`).

```c
while (i < tlv_len) {
    if (tlv_len - i < 2) goto done;
    uint8_t t = tlv[i++], l = tlv[i++];
    if (l > tlv_len - i) goto done;
    const uint8_t *v = tlv + i;
    i += l;
    if (t == 3) { /* nevent/naddr only */
        if (l != 4) goto done;
        uint32_t kind = ((uint32_t)v[0] << 24) | ((uint32_t)v[1] << 16) |
                        ((uint32_t)v[2] << 8) | (uint32_t)v[3];
        if (kind > INT_MAX) goto done;
        decoded_kind = (int)kind;
    }
    /* Parse remaining types using the already bounded v and l. */
}
```

### LN-08 — CONFIRMED · Medium · CWE-400: untrusted NIP-49 input controls scrypt cost before authentication

**Location:** `nips/nip49/src/core/nip49.c:34–37` (`valid_log_n`), `:73–92` (`nostr_nip49_decrypt_secure`), `:200–221` (`nostr_nip49_decrypt`), `nips/nip49/src/core/nip49_kdf.c:6–20` (`nip49_kdf_scrypt`).

**Root cause and reachability:** An imported `ncryptsec` value supplies `log_n`, accepted through 31. Both public decrypt routines use that byte to set `N` before authentication; a checksum does not establish trust. At `r=8`, scrypt's principal workspace scales as `1024 * N` bytes. Even when extreme requests fail, intermediate accepted costs can exceed reasonable process budgets. Reachability is via an application passing an untrusted import string and password to this API, not an established automatic relay-to-import path. The actual allocator, OS, and lower-level refusal behavior were not exercised.

**Remediation:** Apply an explicit per-import policy limit before normalization/KDF, for both decrypt variants. Select the workspace budget per deployment, bound concurrent imports, and require explicit trusted opt-in for higher-cost backups. The public decrypt defaults should not silently allow the full wire range.

```c
static bool import_cost_allowed(uint8_t log_n, uint64_t max_scrypt_bytes) {
    if (!valid_log_n(log_n)) return false;
    return (UINT64_C(1) << log_n) <= max_scrypt_bytes / UINT64_C(1024);
}
/* Both decrypt paths, before normalize_password. */
if (!import_cost_allowed(p.log_n, import_budget_bytes))
    return NOSTR_NIP49_ERR_KDF;
```

### LN-09 — CONFIRMED · Low · CWE-400: NIP-44 admits oversized inputs into decode and MAC work

**Location:** `nips/nip44/src/core/nip44.c:102–150` (`nostr_nip44_decrypt_v2_with_convkey`), `nips/nip44/src/core/nip44_base64.c:27–74` (`nip44_base64_decode`), `nips/nip44/src/core/nip44_padding.c:22–61` (`nip44_pad`, `nip44_unpad`).

**Root cause and reachability:** The implemented two-byte plaintext length limits what can pass unpadding, but decrypt accepts input through the Base64 helper's `INT_MAX` guard before checking any protocol-size maximum. Canonicality checking allocates another encoded copy, then a version-valid payload can reach HMAC before rejection. This path is used for untrusted encrypted content, e.g. `nips/nip17/src/nip17.c:412–442` (`nostr_nip17_unwrap_seal`); upstream relay/event caps constrain that route, not all public callers. The MAC comparison itself uses `CRYPTO_memcmp` and occurs before decrypt/unpad.

**Remediation:** Put the cap at the decrypt entry and check decoded length too. For the currently supported two-byte-length format the maximum is 65,538 ciphertext bytes, plus version, nonce and MAC. Revisit the cap only if the supported format intentionally changes.

```c
enum { MAX_WIRE = 1 + 32 + 2 + 65536 + 32,
       MAX_B64 = 4 * ((MAX_WIRE + 2) / 3) };
if (strnlen(base64_payload, MAX_B64 + 1) > MAX_B64) goto done;
if (nip44_base64_decode(base64_payload, &payload, &payload_len) != 0)
    goto done;
if (payload_len < 1 + 32 + 34 + 32 || payload_len > MAX_WIRE ||
    payload[0] != NOSTR_NIP44_V2) goto done;
```

### LN-10 — CONFIRMED · Low · CWE-244 / CWE-14: private key representations are freed without a reliable wipe

**Location:** `nips/nip19/src/nip19.c:12–45` (`encode32`, `decode32_expect_hrp`, `nostr_nip19_encode_nsec`, `nostr_nip19_decode_nsec`), `nips/nip19/src/bech32.c:35–56,138–152` (checksum workspaces and decode copies), `nips/nip46/src/core/nip46_session.c:807–832` (`nostr_nip46_client_set_secret`), `nips/nip17/src/nip17.c:420–441` (`nostr_nip17_unwrap_seal`).

**Root cause and reachability:** `nsec` export/import creates reversible copies of private keys in byte, 5-bit, and checksum buffers; most are freed without a wipe, and one success-path wipe is an ordinary `memset`. NIP-46 key replacement and the NIP-17 unwrap path similarly rely on ordinary dead stores for old session or temporary stack keys. Wiping can be optimized away, and early returns can leave intermediate copies. The source proves residual-material exposure in these routines, not a remote read primitive; disclosure requires a separate memory-access avenue.

**Remediation:** Wipe every secret-bearing temporary on success and failure before disposal, including Bech32 checksum and raw-symbol workspaces. Use `secure_wipe` (or an equivalent non-elidable primitive); apply it to full known buffer lengths. Use a shared cleanup exit for stack keys, including failed parsing. Do not wipe returned values until the owning caller is finished.

```c
/* decode32_expect_hrp: common exit, after copying only on success. */
done:
    secure_wipe(data8, data8_len);
    secure_wipe(data5, data5_len);
    return rc; /* go_autofree runs after the wipes */

/* nostr_nip46_client_set_secret: allocate first, then replace. */
char *replacement = strdup(secret_hex);
if (!replacement) return -1;
if (s->secret) {
    secure_wipe(s->secret, strlen(s->secret));
    free(s->secret);
}
s->secret = replacement;
```

### LN-11 — SUSPECTED · High if active with bypass enabled · CWE-347: optimized receive may skip verification

**Location:** `libnostr/src/relay_optimized.c:219–278` (`process_envelope`), `:520–625` (`optimized_message_loop`); contrast `libnostr/src/relay.c:1754–1769` (`message_loop`).

**Root cause and reachability:** The optimized reader consumes network messages and the optimized dispatch code accepts `r->assume_valid` in lieu of validation. Envelope parsing enforces required fields but is not cryptographic validation. This would allow unauthenticated EVENT dispatch if a deployed caller actually selects this loop with `assume_valid` true. No selection caller was located within `libnostr/`; the regular message loop always verifies network events. Do not treat this as a deployed bypass.

**Remediation:** If retaining the optimized loop, make network verification mandatory in both worker and inline branches; require the same check for event-valued AUTH before control dispatch as in the regular loop.

```c
/* Inline EVENT branch. Workers must enforce the same validator. */
bool verified = nostr_event_validate(env->event, NULL) == NOSTR_EVENT_VALIDATION_OK;
```

### Review limits and rejected leads

- Receive trace: `connection.c:223–322` takes callback bytes, applies the configured frame cap, and appends a terminator; `connection.c:1722–1754` bounds the copy by destination size. `relay.c:1656–1699` then invokes `nostr_envelope_parse`; `envelope.c:324–375,673–719` selects the compact parser and copies the nested event; `event.c:439–470` enforces the event-size limit and parses into a disposable shadow. The normal path does not use the configurable `json.c` backend fallback. The observable length loss is recorded in LN-02/LN-03; no frame-size arithmetic overflow was established under default caps. Chunk-boundary behavior under the deployed libwebsockets build was not tested.
- NIP-04 legacy CBC decrypt (`nips/nip04/src/nip04.c:460–496`) enforces a 16-byte decoded IV, checks final padding through EVP, and returns a generic decrypt-failure string. CBC does not authenticate independently. No reachable oracle was established: that would require a caller exposing a distinguishable outcome on untrusted ciphertext. No recommendation to alter a deployed wire protocol follows from this observation alone. NIP-49 uses an AEAD adapter, and the NIP-44 MAC is checked before decryption. The comparisons of public event IDs, public keys and canonical Base64 text are not secret comparisons.
- The sampled NIP-46 client response path checks expected sender, recipient tag when configured, and event signature before decrypting (`nip46_session.c:910–979`); the inspected pairing comparison routes through `nip46_ct_streq` (`:3896–3917`). The `sign_event` template path is separate and can use the configurable JSON facade (`:3475–3514`); its downstream caller and selected backends were not fully qualified. NIP-06 supports secure seed allocation and wipes successful derived stack output (`nip06.c:38–79`). These checks do not certify key custody or thread lifecycle.
- Search-based triage covered unsafe string/format and process/temp APIs, untrusted length math, memory ownership and cleanup, and weak randomness. No command injection, hardcoded credential, insecure temp-file path, or weak security RNG was established on the reviewed paths. Subscription/SimplePool teardown, alternative JSON backends, and wider NIP helper/caller coverage were sampled, not exhaustively traced; no absence-of-defect claim is made.

## Investigator Findings: nostr-gobject
<!-- Pair investigator C appends here. -->

Static source review of `nostr-gobject/src/*.c` and `nostr-gobject/include/**` only. **Confirmed** means the wrapper path is traceable in source, not that a crash, disclosure, or remote exploit was reproduced. The C snippets are proposed changes, not applied or compiled.

### GOBJ-01 — CONFIRMED · Medium · CWE-416 (use after free): relay watcher outlives its pool

**Location:** `nostr-gobject/src/nostr_pool.c:185–224` (`on_relay_state_changed`, `watch_relay`, `unwatch_relay`), `:267–286` (`gnostr_pool_finalize`), `:491–496` (`gnostr_pool_get_relays`); signal delivery at `nostr-gobject/src/nostr_relay.c:280–307,345–356`.

**Root cause / reachability:** `watch_relay` installs a raw `self` as signal data. Finalization disconnects only relays still in the store, but the public getter and readable `relays` property expose the actual mutable `GListStore`. A caller can retain a relay and remove it through that store, after which finalizing the pool leaves the relay's handler attached. A later state transition, including one originating at the transport, runs the callback with the stale pool pointer. The store mutation and pool release require host-side actions; a relay peer alone was not shown to cause them. This is not a transfer violation in `gnostr_pool_get_relay`: its return is explicitly borrowed.

**Remediation:** Bind callback lifetime to a weak pool reference and acquire a strong reference for each emission. Keep explicit disconnect on normal pool removal; also register before publishing list membership so a synchronous `items-changed` observer can correctly unwatch on removal. Prefer a read-only view of membership in a future API revision.

```c
typedef struct { GWeakRef pool; } RelayWatch;

static void relay_watch_free(gpointer data, GClosure *closure)
{
    RelayWatch *watch = data;
    (void)closure;
    g_weak_ref_clear(&watch->pool);
    g_free(watch);
}

static void on_relay_state_changed(GNostrRelay *relay, GNostrRelayState old_state,
                                   GNostrRelayState new_state, gpointer data)
{
    RelayWatch *watch = data;
    g_autoptr(GNostrPool) pool = g_weak_ref_get(&watch->pool);
    (void)old_state;
    if (pool)
        g_signal_emit(pool, pool_signals[POOL_SIGNAL_RELAY_STATE_CHANGED], 0,
                      relay, new_state);
}

/* In watch_relay(), keep the existing handler-ID bookkeeping. */
RelayWatch *watch = g_new0(RelayWatch, 1);
g_weak_ref_init(&watch->pool, self);
gulong handler_id = g_signal_connect_data(relay, "state-changed",
    G_CALLBACK(on_relay_state_changed), watch, relay_watch_free, 0);
```

### GOBJ-02 — CONFIRMED · Medium · CWE-416 (use after free): legacy async publish retains no event

**Location:** `nostr-gobject/src/nostr_async.c:27–33,82–117` (`async_data_free`, `nostr_relay_publish_async_thread`, `nostr_relay_publish_async`); `nostr-gobject/include/nostr-gobject-1.0/nostr_async.h:52–63`; `nostr-gobject/src/nostr_relay.c:1227–1295` (`gnostr_relay_publish`).

**Root cause / reachability:** `GTask` retains the wrapper, not the caller's `NostrEvent`. Task data stores the input pointer unchanged, and the header specifies neither transfer nor a borrow lasting through completion. A connected relay's publish path can serialize or pass that pointer to core after the caller releases the event. Worker code also fails to check cancellation before publishing. The input may be an event assembled from untrusted data, but the premature release is an application lifetime condition; no peer-only trigger was established. The similarly borrowed `filter` in `nostr_relay_query_sync_async` does **not** establish another dereference: `gnostr_relay_query_sync` ignores it and rejects the deprecated call (`nostr_relay.c:1299–1313`).

**Remediation:** Take a lossless owned event snapshot synchronously, check cancellation before publish, and free the snapshot at task retirement. Example snapshot for signed events (check the legacy API's accepted event states before adopting a wire round trip; use a structured deep-copy helper if incomplete events must be preserved):

```c
/* Before scheduling; task owns data and the snapshot on every path. */
char *wire = event ? nostr_event_serialize_compact(event) : NULL;
data->event = wire ? nostr_event_new() : NULL;
gboolean copied = data->event &&
    nostr_event_deserialize_signed(data->event, wire, NULL) == NOSTR_EVENT_VALIDATION_OK;
free(wire);
g_task_set_task_data(task, data, (GDestroyNotify)async_data_free);
if (!copied) {
    g_task_return_new_error(task, NOSTR_ERROR, NOSTR_ERROR_INVALID_EVENT,
                            "Cannot snapshot event for publication");
    g_object_unref(task);
    return;
}
/* Worker prologue. This does not cancel a publication already submitted. */
if (g_task_return_error_if_cancelled(task))
    return;
/* async_data_free(): before g_free(data). */
if (data->event)
    nostr_event_free(data->event);
```

### GOBJ-03 — CONFIRMED · Medium · CWE-362 / CWE-416: publish does not pin the core relay across shutdown

**Location:** `nostr-gobject/src/nostr_async.c:82–116` (`nostr_relay_publish_async_thread`, `nostr_relay_publish_async`); `nostr-gobject/src/nostr_relay.c:662–684,1227–1295` (`gnostr_relay_dispose`, `gnostr_relay_publish`); `nostr-gobject/src/nostr_relay_worker.c:207–228` (`gnostr_relay_workers_shutdown`).

**Root cause / reachability:** The worker calls a routine that checks `self->relay` and later reads it again to publish (and to check AUTH when NIP-11 is enabled). The terminal drain explicitly runs dispose even on strongly referenced wrappers; dispose clears the field under `core_lock` and queues its owned core ref for release. The publish worker takes neither the lock nor an independent core ref, and the legacy `GTask` worker is not admitted to the relay runtime's active-work drain. The resulting race can hand off a stale or cleared pointer. In NIP-11 builds the worker can also race the owner-context assignment of `nip11_info` (`nostr_relay.c:1503–1515`). This requires local publication overlapping shutdown or mutable relay state; remote traffic can affect timing but does not itself establish that overlap.

**Remediation:** Perform wrapper/policy work on the relay owner context, then pass only owned snapshots to any transport worker. Pin the core under the same lock used by dispose, use only that pin for dependency calls, and match runtime admission with retirement so shutdown cannot overtake admitted work. The acquire/release bracket below belongs in `gnostr_relay_publish`; use one cleanup path for all intermediate failures and have the legacy async entry dispatch owner-context work rather than calling this wrapper from a `GTask` worker.

```c
if (!gnostr_relay_worker_enter()) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_CLOSED, "Relay runtime is closed");
    return FALSE;
}
g_mutex_lock(&self->core_lock);
NostrRelay *core = self->relay ? nostr_relay_ref(self->relay) : NULL;
g_mutex_unlock(&self->core_lock);
if (!core) {
    gnostr_relay_worker_leave();
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_CLOSED, "Relay is closed");
    return FALSE;
}
/* Owner-context policy checks here, then submit with core, not self->relay. */
nostr_relay_publish(core, event);
nostr_relay_free(core);
gnostr_relay_worker_leave();
```

### GOBJ-04 — CONFIRMED · Medium · CWE-416 (use after free): string replacement frees an alias before copying it

**Locations / root cause:** All three paths accept public string arguments without prohibiting aliasing. The arguments can refer to data the *same object* returns via its getters. A successful validation or core call does not make the later copy safe.

- `nostr-gobject/src/nostr_bip39.c:142–156,203–222,290–295` (`update_mnemonic_state`, `gnostr_bip39_set_mnemonic`, `gnostr_bip39_get_mnemonic`): the helper wipes and frees the prior mnemonic, then duplicates and re-reads the input. The header documents the getter as transfer-none (`nostr_bip39.h:117–124`).
- `nostr-gobject/src/nostr_nip49.c:211–253,282–287` (`gnostr_nip49_decrypt`, `gnostr_nip49_get_ncryptsec`): on successful decrypt it frees the saved ciphertext before duplicating the argument, even when the argument came from that object's getter.
- `nostr-gobject/src/nostr_nip46_client.c:258–281,780–784` (`gnostr_nip46_client_connect_to_bunker`, `gnostr_nip46_client_get_bunker_uri`): on successful connect/setup it frees the saved URI before duplicating the supplied URI. This branch is conditional on the core accepting the request; the wrapper's success-path alias defect is visible without assuming a specific out-of-scope core state machine.

**Reachability:** These inputs may originate in import or pairing flows, but the alias must be supplied by the host application. No raw network-to-alias path was verified.

**Remediation:** Duplicate before replacing; compute mnemonic metadata from the new owned copy, and wipe secret-bearing old strings. Use the same ordering for `bunker_uri` (with wipe) and `ncryptsec` (ordinary free).

```c
/* update_mnemonic_state(): retain existing notifications afterward. */
gchar *next = g_strdup(mnemonic);
if (self->mnemonic) {
    secure_wipe(self->mnemonic, strlen(self->mnemonic) + 1);
    g_free(self->mnemonic);
}
self->mnemonic = next;
self->word_count = count_words(next);
self->is_valid = next != NULL && nostr_bip39_validate(next);
/* In gnostr_nip49_decrypt(), after successful decrypt: */
gchar *replacement = g_strdup(ncryptsec);
g_free(self->ncryptsec);
self->ncryptsec = replacement;
```

### GOBJ-05 — CONFIRMED · Low · CWE-244 / CWE-14: temporary and stored key material is not reliably erased

**Location:** `nostr-gobject/src/nostr_nip19.c:139–152,176–187,279–291` (`gnostr_nip19_get_property`, `gnostr_nip19_finalize`, `gnostr_nip19_decode`); `nostr-gobject/src/nostr_nip49.c:175–195,225–242,265–273` (`gnostr_nip49_encrypt`, `gnostr_nip49_decrypt`, `gnostr_nip49_decrypt_to_keys`); `nostr-gobject/src/nostr_bip39.c:40–50,64–75` (`gnostr_bip39_get_property`, `gnostr_bip39_finalize`).

**Root cause / reachability:** Decoding an `nsec` saves both its Bech32 and plaintext hex forms, then releases both with ordinary `g_free`. Its raw stack key has only a dead-store `memset` on success. NIP-49 likewise uses ordinary `memset` before return/free, and skips cleanup on some error returns (including partial hex conversion on encrypt). Separately, the NIP-19 Bech32 and BIP-39 mnemonic string properties make unmanaged plaintext copies when read; the BIP-39 finalizer wipes only its internal copy. This is a memory-residue risk for real imported/generated secrets; disclosure requires access to residual process memory, a dump, or a consumer copying the property. Optimizer behavior was not measured.

**Remediation:** Use the same compiler-resistant `secure_wipe` primitive already used by `nostr_keys.c` and `nostr_bip39.c`; run cleanup on both success and failure. Deprecate generic string properties for plaintext secrets, then migrate consumers to explicit secret access with a wiping destructor (a public API decision, not just a finalizer fix).

```c
/* gnostr_nip19_finalize(), before freeing either representation. */
if (self->entity_type == GNOSTR_BECH32_NSEC) {
    if (self->bech32) secure_wipe(self->bech32, strlen(self->bech32) + 1);
    if (self->hex) secure_wipe(self->hex, strlen(self->hex) + 1);
}
/* gnostr_nip49_decrypt(), immediately after the core call. */
gchar *hex = ok ? bytes_to_hex_nip49(privkey32, sizeof privkey32) : NULL;
secure_wipe(privkey32, sizeof privkey32);
if (!ok)
    return NULL;
/* gnostr_nip49_decrypt_to_keys(), before g_free(privkey_hex). */
secure_wipe(privkey_hex, strlen(privkey_hex) + 1);
```

### GOBJ-06 — CONFIRMED · Low · CWE-209 (sensitive information in error messages): pairing URI or key import echoed verbatim

**Location:** `nostr-gobject/src/nostr_nip46_client.c:268–273` (`gnostr_nip46_client_connect_to_bunker`); `nostr-gobject/src/nostr_nip19.c:249–258,279–285` (`gnostr_nip19_decode`). `nostr-gobject/src/nostr_nip46_bunker.c:401–427` (`gnostr_nip46_bunker_issue_uri`) shows the pairing API accepting a secret and treating the resulting URI as sensitive.

**Root cause / reachability:** Failed pairing and NIP-19 import construct a `GError` from the entire supplied string, including malformed inputs that may still carry a pairing secret or private-key text. The error object itself contains the material; disclosure outside the caller requires that caller to display, log, or forward it. The formats are literals, so this is not format-string injection.

**Remediation:** Report the operation and error category without including the URI or input text. Apply the same rule across decode branches rather than relying on prefix matching to identify secrets.

```c
/* Failed pairing setup. */
g_set_error_literal(error, NOSTR_ERROR, NOSTR_ERROR_CONNECTION_FAILED,
                    "Invalid or unsupported pairing URI");
/* Failed NIP-19 inspection/decoding. */
g_set_error_literal(error, NOSTR_ERROR, NOSTR_ERROR_PARSE_FAILED,
                    "Invalid NIP-19 value");
```

### GOBJ-07 — CONFIRMED · Low · CWE-197 (numeric truncation): relay message-limit check narrows serialized length

**Location:** `nostr-gobject/src/nostr_relay.c:1274–1295` (`gnostr_relay_publish`, NIP-11 enabled).

**Root cause / reachability:** The serialized `size_t` length is narrowed to `int` before comparison against a positive relay limit; when the length is not representable as `int`, the check can admit oversized messages on ordinary target implementations. Reaching that case requires a locally supplied event large enough to serialize beyond `INT_MAX`, plus a connected relay and enabled NIP-11. No practical remote path was established. If serialization fails, the same wrapper currently skips the size check and proceeds to publish.

**Remediation:** Fail closed when serialization fails; compare in `size_t` after the existing positive-limit check.

```c
if (lim->max_message_length > 0) {
    char *json = nostr_event_serialize_compact(event);
    if (!json) {
        g_set_error_literal(error, NOSTR_ERROR, NOSTR_ERROR_INVALID_EVENT,
                            "Cannot serialize event for size check");
        return FALSE; /* use the common cleanup path with GOBJ-03 */
    }
    size_t len = strlen(json);
    free(json);
    if (len > (size_t)lim->max_message_length) {
        g_set_error(error, NOSTR_ERROR, NOSTR_ERROR_MESSAGE_TOO_LARGE,
                    "Event exceeds relay limit of %d bytes", lim->max_message_length);
        return FALSE;
    }
}
```

### Review limits and rejected leads

- The focused pattern search returned no direct `strcpy`, `strcat`, `sprintf`, `gets`, `system`, `popen`, `rand`, `mktemp`, or `tmpnam` matches. The three `len * 2 + 1` hex helpers received fixed-size key inputs in the paths reviewed. This is not proof against indirect command/path injection, bounds defects, insecure files, or resource leaks.
- The traced subscription constructor/failure ownership path did not establish a double-unref. Pool relay lookups return documented borrows; concurrent use of such a borrow would depend on an unverified caller/threading contract, so it is not counted. No allocator mismatch is asserted solely from a wrapper forwarding a native pointer: verify the producer's allocator and transfer contract before changing it. In particular, `gnostr_event_set_tags()` defers to the core setter; ownership cannot be classified from this scope alone.
- `gnostr-identity.c` did not expose a reviewed private-key property, and `gnostr-signer-bridge.c:15–26,50–80` forwards through an app-installed vtable rather than storing keys. Its startup-only installation contract was not audited in consumers. `gn-vault.h:49–58` explicitly requires native inputs to remain valid through completion; the borrowed task pointers do not by themselves show a contract violation. Core grant destruction and its key wiping were not verified here.
- No builds, tests, dynamic analysis, compiler checks, or out-of-scope consumer traces were performed. The remaining APIs were not exhaustively proven safe.

## Investigation Log

### Phase 1-2 — Triage & context seeding
Scoped to signet/ (~57k LOC), libnostr/ (~33k), nostr-gobject/ (~49k), nips/ (~85k). Prior-audit survey (explore agent) found open NIP-42 AUTH protocol findings and a clean-but-dated GLib memory audit. Context builder seeded security-critical full files + codemaps; initial oracle pass flagged relay/subscription/NIP-46/mgmt/store as top attack surface.

### Phase 3 — Parallel pair investigators (disjoint scopes)
- **Pair A (signet app):** 6 confirmed + 1 suspected. Traced D-Bus TCP auth -> dispatch -> custody signing end-to-end.
- **Pair B (libnostr + nips):** 10 confirmed + 1 suspected. Traced websocket frame -> JSON parse -> event validation.
- **Pair C (nostr-gobject):** 7 confirmed. Focused on refcount/ownership/async lifetime.
Two pair sessions failed with Codex provider lifecycle errors ("session not ready", missing thread ID); resolved by starting fresh sessions per protocol.

### Phase 4 — Orchestrator spot-checks & dead-code resolution
- Verified GOBJ-04 (nip49 decrypt alias UAF at nostr_nip49.c:241-242) and GOBJ-01 (pool watcher raw `self` at nostr_pool.c:204-208) by direct read: **confirmed as reported**.
- Verified LN-01 flow at relay.c:1735-1777 (ban keyed on claimed pubkey before validation): **confirmed**.
- Verified LN-02 at nostr_json_parse.c:122-176 (\`u0000 encodes to 0x00 in output buffer, no rejection): **confirmed**.
- Verified SG-01 at store.c:3208-3232 (unfenced identities sign with currently-stored key regardless of session-proved key): **confirmed**.
- **LN-11 RESOLVED to dead code:** `relay_optimized.c` is absent from libnostr/CMakeLists.txt (explicit source list, lines 50-80) and meson.build; `optimized_message_loop` has no header declaration and zero callers repo-wide (12,190 files searched). `assume_valid=true` is set by simplepool.c:1055 and 4 nostr-gobject sites, but the compiled relay.c message_loop never reads it for network events (relay.c:1754-1769 comment + code). Removed from the vulnerability register; retained as an informational landmine note.

### Phase 8 — Fix batch 4 landed (nostrc-b207v, 2026-11-30)
SG-01..07 fixed in signet (working tree): TCP session signing bound to the session-proved pubkey inside custody (rotation returns Unauthenticated); separate hard-capped unpaired NIP-46 replay budget + daemon wiring; TCP admission cap (64) + 30 s pre-auth expiry sweep; challenge issuance rejects at capacity (429) instead of evicting live proofs; bootstrap plaintext wipe; replay config range validation + constructor wrap guard; CTAP-HID fragment 5 s deadline. Version: signet stays 0.10.0 Unreleased (manifest entry). Verification: selection:signet 11/12 (1 failure = deployment_contract, missing python3-jsonschema capability — environmental, fails visibly per policy); all daemon integration tests pass (daemon_startup, dbus_tcp_daemon, dbus_tcp_authorized, dbus_credential_grants, backend_admission, memory_hardening, lease_prune); ASan clean on bootstrap_security/bootstrap_wipe/challenge_transports/dbus_tcp_authorized. Tests asserting the old challenge-eviction contract were updated to the rejection contract (flood → 429s; pre-flood proofs still authenticate). Residual noted in bead: pairing-admission traffic shares the unpaired budget (pairing DoS bounded to that class), and an id seen pre-pairing can execute once post-pairing (no cross-class contains API in the replay cache).

### Phase 7 — Fix batch 3 landed (nostrc-m1z51, 2026-11-30)
GOBJ-01..07 fixed in nostr-gobject (working tree): pool watcher weak-ref binding; deprecated publish_async owned event snapshot + cancellation check; gnostr_relay_publish core pin under core_lock + worker-runtime registration (fails G_IO_ERROR_CLOSED when closed); duplicate-before-replace in bip39/nip49/nip46-client setters; secure_wipe across NIP-49/NIP-19 secret paths incl. error paths; GError redaction for pairing URI + all 8 NIP-19 decode branches; NIP-11 size check in size_t, fail-closed on serialization failure. Version: nostr-gobject stays 3.1.0 Unreleased (manifest entry). Verification: 16/17 nostr-gobject ctest pass; the one failure (test_nostr_gobject_integ_event_flow SIGTRAP) was investigated to root cause: a latent third_party/nostrdb writer-thread double-free (nostrdb.c:8132) exposed — not authored — by batch-1 heap layout changes, confirmed via stash test and a pre-batch-1 worktree build; ASan trace captured; tracked as nostrc-y3myb. ASan+UBSan clean on relay_connect, relay_teardown, nip19, lifecycle_leaks, worker_shutdown, event binaries (incl. /pool/multi-sub/outlives-pool covering GOBJ-01).

### Phase 6 — Fix batch 2 landed (nostrc-tjlmf, 2026-11-30)
LN-05/06/07/08/09/10/13 + LN-11 cleanup fixed (working tree): bech32 hardening (input cap 4096, alloc checks, 5-bit symbol validation, immutable lookup replacing the racy lazy rev-table); TLV strictness in all four NIP-19 decoders (dangling/truncated rejects, required fields, NUL rejection, unsigned kind); nip46_session set_secret dup-first + secure_wipe; nip17 unwrap key/plaintext wipes (both unwrappers); nip49 scrypt budget 1 GiB (log_n ≤ 20) on both decrypt variants; nip44 decrypt entry caps (MAX_WIRE 65,603 / MAX_B64 87,472); nostr_tags_get_all/filter_out deep-copy (LN-13); relay_optimized.c deleted (LN-11). Versions: nip19 0.2.0, nip44 0.1.1, nip17 0.1.1, nip46 0.2.2, libnostr 2.5.0 — all stay Unreleased (manifest entry added). Verification: nip19/nip44/nip49/nip17/nip46/libnostr suites pass (120 tests incl. nip55l_nip44_b64 and gnostr-test-nip46-e2e downstream consumers); ASan+UBSan clean on nip19 + parsing suites; new regression cases (7 TLV/bech32 strictness cases, LN-13 free-both-orders).

### Phase 5 — Fix batch 1 landed (nostrc-c8vr2, 2026-11-30)
LN-01/02/03/04/12 fixed in libnostr (working tree; pending commit at time of writing):
- LN-01: invalid-signature author ban machinery removed from relay.c + relay-private.h (private helpers only; exported `nostr_limit_invalidsig_*` getters retained for ABI; `event_invalidsig_record` metric renamed `event_validation_rejected`, `event_ban_drop` gone).
- LN-02: decoded U+0000 rejected in `nostr_json_parse_string`.
- LN-03: raw embedded NUL rejected at WebSocket ingress with `LWS_CLOSE_STATUS_INVALID_PAYLOAD`.
- LN-04/LN-12: both tag serializers rewritten (indexed writes, checked growth, NULL propagation); event parser detects silent tag-append OOM; additive `nostr_limit_max_tag_elements()` (default `NOSTR_MAX_TAG_ELEMENTS`=1024, env-configurable) enforced in the tag parse loop with `NOSTR_JSON_ERR_TAG_LIMIT`.
- Version: libnostr stays 2.5.0 Unreleased (decision recorded in VERSION_MANIFEST.md).
- Verification: fresh Debug build (the pre-existing build-default-ci cache was stale after a Homebrew OpenSSL @3->@4 move — unrelated); 72/72 libnostr ctest pass; ASan+UBSan build clean on test_parsing_audit, test_event_validation, test_misc_audit; new regression cases in test_parsing_audit.c (decoded-NUL rejection incl. \\\\u0001 control + surrogate-pair acceptance, exact serializer output pins, element-limit boundary at lim and lim+1). LN-01/LN-03 have no unit-level harness (structural removal + ingress guard; existing relay/networking suites cover no-regression). Unrelated pre-existing break observed and NOT fixed (out of scope): marmot-gobject sources pick up stale Homebrew headers from /opt/homebrew/include when building gnostr plugin test targets in a fresh tree.

### Phase 4b — Oracle synthesis + verification of new candidates
Oracle severity audit: LN-01/LN-02/SG-01 correctly Medium; LN-07/GOBJ-07 better Low; allocation-failure findings are defective failure handling, not reliable remote crashes. Composition analysis: LN-01+LN-02+LN-03 are independent boundary failures; no combined primitive established (no NUL-based ban evasion; same-id/different-verified-content not demonstrated).
Oracle proposed two missed candidates; both verified by direct read:
- **LN-12 quadratic tag serialization** — tag.c:178-227 strcat-per-element; event.c:275 limits tag count (default 100) but the element loop at event.c:292-330 has no per-tag element limit; canonical serialization runs during id recomputation before signature verification succeeds. CONFIRMED.
- **LN-13 tag collection aliasing** — tag.c:230-250 (`nostr_tags_get_all`) and :252-269 (`nostr_tags_filter_out`) copy raw `NostrTag*` into a new collection; `nostr_tags_free` (tag.c:127-134) frees each element. Freeing both collections double-frees. No in-scope caller found; API-contract defect. CONFIRMED (structurally), Low.

## Root Cause — Consolidated Vulnerability Register

Full evidence and per-finding remediation code live in the three Investigator Findings sections above. Ranking reflects reachability prerequisites (most findings require an enabled listener, an application-level caller, or an allocation failure — none were shown remotely triggerable by an unauthenticated network peer alone in default configuration).

### New findings from oracle synthesis (orchestrator-verified)

#### LN-12 — CONFIRMED · Medium · CWE-400 / CWE-407: pre-auth quadratic tag serialization during canonicalization

**Location:** `libnostr/src/tag.c:178–227` (`nostr_tag_to_json`), `:319–365` (`nostr_tags_to_json`); no per-tag element limit at `libnostr/src/event.c:292–330` (only `nostr_limit_max_tags_per_event()`, default 100, at `event.c:275`).

**Root cause:** Each element is appended with `strcat` on the growing buffer, rescanning it from the start: serializing one tag of N elements costs O(N²) byte scans. Event validation recomputes the canonical event id — which serializes all tags — before the Schnorr signature check completes, so any incoming `EVENT` frame triggers this work pre-authentication. Frame/event size caps bound input bytes but a frame of S bytes can encode ~S/2 empty strings in a single tag (`["e","","","",…]`), turning ~64 KiB of input into ~10⁹ scan operations. Fresh claimed pubkeys avoid the LN-01 per-author failure threshold.

**Remediation:** Replace strcat building with indexed writes (`memcpy` at a running offset after the existing capacity check) or an amortized-linear GString-style builder, and add a per-tag element-count limit alongside the tag-count limit:

```c
/* event.c, inner element loop, after ++element_count */
if (++element_count > (size_t)nostr_limit_max_tag_elements()) {
    nostr_tag_free(tag); nostr_tags_free(parsed);
    JFAIL_EV(NOSTR_JSON_ERR_TAG_LIMIT, t);
}
/* tag.c: after the capacity check, write at offset instead of strcat */
buffer[len] = '"';
memcpy(buffer + len + 1, escaped, escaped_len);
buffer[len + 1 + escaped_len] = '"';
len += escaped_len + 2;
```

#### LN-13 — CONFIRMED (structural) · Low · CWE-415 / CWE-672: tag filter collections alias and double-free

**Location:** `libnostr/src/tag.c:230–250` (`nostr_tags_get_all`), `:252–269` (`nostr_tags_filter_out`), destructor `:127–134` (`nostr_tags_free`).

**Root cause:** Both filters shallow-copy raw `NostrTag *` into a new `NostrTags`, but `nostr_tags_free` destroys every element — so destroying the original and a filtered result double-frees each shared tag, and destroying only the original leaves the filtered result dangling. No in-scope caller was found, so no live trigger is established; this is an API-contract landmine (returned collection looks owned but is borrowed).

**Remediation:** Either deep-copy matching tags in both filters, or make the contract explicit: rename to `…_borrowed`, document that the result must be released with a shallow `free` of the array only (add `nostr_tags_free_shallow`), and assert ownership in the header:

```c
void nostr_tags_free_shallow(NostrTags *tags) { /* borrowed elements */
    if (!tags) return;
    free(tags->data);
    free(tags);
}
```

### Register (by severity)

| # | Sev | CWE | Component | Defect | Detail |
|---|-----|-----|-----------|--------|--------|
| SG-01 | Medium | CWE-613 | signet | TCP session signs with replacement key after identity rotation — **FIXED (nostrc-b207v)** | Investigator Findings: signet |
| SG-02 | Medium | CWE-770 | signet | Unpaired relay senders consume shared signing replay budget — **FIXED (nostrc-b207v)** | " |
| SG-03 | Medium | CWE-770 | signet | Anonymous TCP peers retained without admission bound — **FIXED (nostrc-b207v)** | " |
| SG-04 | Medium | CWE-400 | signet | New unauthenticated challenges evict outstanding live proofs — **FIXED (nostrc-b207v)** | " |
| LN-01 | Medium | CWE-345 | libnostr | Invalid events poison local author ban via claimed pubkey — **FIXED (nostrc-c8vr2)** | Investigator Findings: libnostr + nips |
| LN-02 | Medium | CWE-158 | libnostr | Decoded \\u0000 stored in JSON string; canonicalizer authenticates prefix only — **FIXED (nostrc-c8vr2)** | " |
| LN-04 | Medium | CWE-476/401 | libnostr | Tag serializers crash/leak on allocation failure; realloc-loses-pointer — **FIXED (nostrc-c8vr2)** | " |
| LN-05 | Medium | CWE-476 | nips/nip19 | Bech32 decode dereferences unchecked allocations on attacker text — **FIXED (nostrc-tjlmf)** | " |
| LN-08 | Medium | CWE-400 | nips/nip49 | Untrusted ncryptsec controls scrypt cost (log_n ≤ 31) pre-auth — **FIXED (nostrc-tjlmf)** | " |
| LN-12 | Medium | CWE-400 | libnostr | Pre-auth quadratic tag serialization (above) — **FIXED (nostrc-c8vr2)** | this section |
| GOBJ-01 | Medium | CWE-416 | nostr-gobject | Relay watcher callback outlives pool (stale `self`) — **FIXED (nostrc-m1z51)** | Investigator Findings: nostr-gobject |
| GOBJ-02 | Medium | CWE-416 | nostr-gobject | Legacy async publish retains no event reference — **FIXED (nostrc-m1z51)** | " |
| GOBJ-03 | Medium | CWE-362/416 | nostr-gobject | Publish races relay dispose/shutdown (unpinned core pointer) — **FIXED (nostrc-m1z51)** | " |
| GOBJ-04 | Medium | CWE-416 | nostr-gobject | Setter frees aliased buffer before duplicating (bip39/nip49/nip46) — **FIXED (nostrc-m1z51)** | " |
| SG-05 | Low | CWE-244 | signet | Bootstrap handoff leaves plaintext pairing material in freed heap — **FIXED (nostrc-b207v)** | signet section |
| SG-06 | Low | CWE-195 | signet | Negative replay config values become huge unsigned limits — **FIXED (nostrc-b207v)** | " |
| LN-03 | Low | CWE-158 | libnostr | Receive path truncates at raw embedded NUL — **FIXED (nostrc-c8vr2)** | libnostr+nips section |
| LN-06 | Low | CWE-362 | nips/nip19 | Bech32 reverse table published before init (first-call race) — **FIXED (nostrc-tjlmf)** | " |
| LN-07 | Low | CWE-20/758 | nips/nip19 | Malformed TLV accepted; signed-shift kind parsing — **FIXED (nostrc-tjlmf)** | " |
| LN-09 | Low | CWE-400 | nips/nip44 | Oversized inputs admitted into base64 decode + MAC work — **FIXED (nostrc-tjlmf)** | " |
| LN-10 | Low | CWE-244/14 | nips + libnostr | Private-key representations freed without reliable wipe (memset elidable) — **FIXED (nostrc-tjlmf)** | " |
| LN-13 | Low | CWE-415 | libnostr | Tag filter collections alias + double-free (above) — **FIXED (nostrc-tjlmf)** | this section |
| GOBJ-05 | Low | CWE-244/14 | nostr-gobject | Key material not reliably erased (nsec/bip39/nip49) — **FIXED (nostrc-m1z51)** | nostr-gobject section |
| GOBJ-06 | Low | CWE-209 | nostr-gobject | Pairing URI / key material echoed verbatim in GError text — **FIXED (nostrc-m1z51)** | " |
| GOBJ-07 | Low | CWE-197 | nostr-gobject | Relay message-limit check narrows size_t to int — **FIXED (nostrc-m1z51)** | " |
| SG-07 | SUSPECTED · Low | CWE-400 | signet | Abandoned CTAP-HID fragments occupy slots — **hardening landed (nostrc-b207v)** | signet section |
| LN-11 | REMOVED | CWE-347 | libnostr | `relay_optimized.c` assume_valid bypass — dead code; **file deleted (nostrc-tjlmf)** | below |

**LN-11 landmine note (Informational):** `relay_optimized.c` is excluded from CMake/meson builds and `optimized_message_loop` has no callers, so its `verified = r->assume_valid || …` bypass (relay_optimized.c:266) is unreachable today. But `assume_valid=true` is set on live relays by `simplepool.c:1055` and four nostr-gobject sites (nostr_relay.c:618, nostr_simple_pool.c:527/745/1068) — if the file is ever added to a build, network signature verification is silently skipped. **Delete relay_optimized.c or #if 0 it with a build-breaking comment; do not leave it one CMake line away from a critical bypass.** The 2026-04-29 protocol audit's F01 (shared dispatch) was never completed.

## Recommendations

Ordered by risk-reduction value. Per-finding patched code is in the Investigator Findings sections.

1. **libnostr receive path hardening (highest value, one subsystem):**
   - LN-01: stop attributing validation failures to the claimed author pubkey; keep per-connection invalid-frame accounting instead (relay.c:1735–1777).
   - LN-02/LN-03: reject decoded U+0000 in `nostr_json_parse_string` and raw embedded NUL at websocket ingress (connection.c queue point); close on invalid payload.
   - LN-12: indexed writes in tag serializers + per-tag element limit.
   - LN-04: NULL-check escape/serialize results; never overwrite the sole buffer pointer with realloc's return; make tag-append failures abort parsing.
2. **signet admission & session binding:** SG-01 (bind TCP authorization to the session-proved key, checked inside the custody callback), SG-02 (separate replay budgets for bound vs unpaired), SG-03 (connection cap + pre-auth deadline), SG-04 (reject-at-capacity instead of evicting live challenges).
3. **NIP parsing robustness:** LN-05 (check every allocation in bech32 decode, bound input length first), LN-07 (strict TLV trailing-byte/required-field validation, unsigned kind shift), LN-08 (per-import scrypt cost budget policy), LN-09 (protocol-size cap at nip44 decrypt entry).
4. **nostr-gobject lifetime fixes:** GOBJ-01 (weak-ref callback binding), GOBJ-02/03 (owned event snapshot + core-relay pin across async publish, single cleanup path), GOBJ-04 (duplicate-before-replace in all three setters).
5. **Secret hygiene sweep (cross-component):** SG-05, LN-10, GOBJ-05 — route every key-material free through a compiler-resistant `secure_wipe`/`sodium_memzero` on success AND error paths; audit `memset` on secrets as elidable dead stores; stop exposing plaintext secrets as GObject string properties (GOBJ-05 API note); redact secrets from GError text (GOBJ-06).
6. **Delete or formally quarantine `relay_optimized.c`** (LN-11 note) and complete the 2026-04-29 audit's F01 shared-dispatch recommendation if an optimized path is ever revived.
7. **Config validation:** SG-06 — range-check all signed integers before unsigned assignment; validate constructor inputs independently.

## Preventive Measures

**Compiler hardening (apply to all four components):**
- `-Wall -Wextra -Wconversion -Wsign-conversion -Wformat=2 -Wshadow -Wstrict-prototypes -Werror=format-security`
- `-fstack-protector-strong -fstack-clash-protection -fcf-protection=full`
- `-D_FORTIFY_SOURCE=2` (with `-O2`), `-fPIE -pie`, linker `-Wl,-z,relro,-z,now -Wl,-z,noexecstack`
- `-fsanitize=address,undefined` in CI builds (repo already has build_asan dirs — wire into a gated test run); `-fsanitize=thread` for relay/subscription/pool concurrency paths.

**Static analysis:** Coverity or clang-static-analyzer (`scan-build`) on the receive/custody paths; `cppcheck --enable=warning,performance,portability --std=c11`; CodeQL C/C++ queries for TAINTED_STRING → allocation-size and strcpy/strcat sinks; Semgrep rules banning raw `strcpy/strcat/sprintf/gets/system/popen/rand` (the existing greps show hex-encode sprintf loops are the only remaining sprintf pattern — convert them to a checked `bytes_to_hex` helper once).

**Fuzzing (matches docs/fuzzing.md direction):** libFuzzer/AFL++ harnesses for `nostr_json_parse_string`, `nostr_envelope_deserialize_compact`, bech32/TLV decode (nip19), nip49 import, nip44 decrypt, and fido_cbor load — all are untrusted-input parsers. Add a frame-size-matrix fuzz seed corpus.

**Process:** adopt the secure-wipe helper repo-wide (single primitive, e.g. libsodium `sodium_memzero`); document string ownership/transfer in headers at every libnostr↔nostr-gobject boundary (GOBJ/LN-13 class); require per-author + per-connection resource budgets at every unauthenticated admission point (SG-02/03/04, LN-08 pattern); CI gate that new network-admission code must name its resource bound.


