# Shared libpeas plugin interface: focused critique

**Date:** 2026-12-18
**Plan:** `docs/plans/shared-libpeas-plugin-interface-2026-12-18.md`
**Baseline:** the generated plan section of `prompt-exports/oracle-plan-2026-12-18-143420-plan-shared-libpeas-7e09.md` (line 135 to the end)
**Status:** review only. No code, plan or tracker changes were made, and nothing was built or run.

## Scope

This review covers omissions relative to the export, seams that are under-specified, contradicted or wrongly referenced, design details the code disproves or a simpler design replaces, requirements that neither document addresses, and questions that would change the design. The binding decisions in plan §2 are out of scope. The deliberate corrections in plan §11 are not reported as omissions. I did not re-verify the §11 corrections, and nothing I checked contradicts them.

Three seams were spot-checked against the code:
- (a) the work-item dependencies in plan §8;
- (b) the v17 schema design against `gnome/groundhog/src/store/gh-store-schema.c`;
- (c) the claim that Gnostr's `query_events` callers must become async before the ABI change.

**Fidelity to the export.** The plan carries almost all of the export's implementation detail, usually expanded with file and line references. I found no material content that was dropped or weakened. The problems below are gaps in both documents, or places where the plan's own additions (the §8 dependency table) are inconsistent.

## Spot-check answers

- **(a) Dependencies.**
  - WI-6 *can* precede WI-8: the calls targets already link the conversation model (finding 2).
  - WI-8 does not genuinely need WI-6 (finding 2).
  - WI-11 genuinely needs both WI-9 and WI-10, but only once a plugin-to-plugin service mechanism exists, and the plan does not define one (finding 4).
  - WI-5 has a missing dependency on WI-4 (finding 1).
- **(b) v17 `(backend_id, backend_key)`.**
  - The unique key matches: v1 declares `UNIQUE (backend, backend_key)` (`gh-store-schema.c:40`), so this is a direct substitution.
  - Three things around it are wrong or missing: the migration runner cannot run the step as described (finding 5); the rebuild misses triggers on another table (finding 6); and a persisted, derived room-key encoding defeats the backend scoping (finding 8).
  - The open question about outbox encodings is already answered by the code (finding 7).
- **(c) `query_events` going async.**
  - The claim is consistent with the `NostrPluginEventStore` contract: there is no sync operation, and main-thread transactions are forbidden.
  - The legacy function is synchronous and opens a nostrdb transaction inline (`apps/gnostr/src/gnostr-plugin-api.c:1678-1690`).
  - The claim is under-scoped, though, and its mechanism is unstated (finding 10).

## Findings

Severity: **High** means the plan cannot be implemented as written, or a stated test or invariant cannot hold. **Medium** means a material seam is unspecified or inconsistent. **Low** means bookkeeping.

### 1. High: WI-5's "done when" depends on Gnostr hosting the new SDK, which only WI-4 provides (§8, §9.4)
WI-5 requires that "the same fixture binary loads in Gnostr and Groundhog". Its only listed dependency is WI-2, but Gnostr cannot load a `nostr-plugin` module until the WI-4 cutover.

**Correction:** move the cross-host proof out of WI-5 and into WI-12, or into whichever of WI-4 and WI-5 lands second. Do not add a WI-5 → WI-4 edge: that would block the whole Groundhog track on an XL Gnostr item for one test.

### 2. High: WI-8 → WI-6 is not a genuine blocker, and the real runtime dependency of WI-9 and WI-10 is implicit (§8)
- **WI-6 before WI-8 is feasible.** `groundhog-calls` links `groundhog-conversations`, and `groundhog-call-ui` links `groundhog-conversation-ui` (`gnome/groundhog/CMakeLists.txt:4210-4211`, `:4240`). So `groundhog-feature-runtime` will contain the enum-based conversation model from WI-6 onwards. WI-8 then rewrites the model inside the private runtime, which is acceptable because the cohort is exact-build. WI-8 must also update any use of `GhConversationBackend` in the calls module.
- **WI-8 does not need the runtime DSO.** It needs `GhPluginHost` (WI-5), which owns the registry. Bundled services stay behind in-process adapters.
- **WI-9 and WI-10 do need the DSO.** They inherit it only transitively through WI-8 → WI-6.

**Correction:**
- Set WI-8's dependency to WI-5.
- Set WI-9 and WI-10 to depend on WI-6 and WI-8.
- If WI-8 is serialized after WI-6 to avoid merge conflicts in `CMakeLists.txt` and `gh-conversation*`, label that as scheduling, not a blocking edge, per `AGENTS.md`.

### 3. Medium: §8 and §9.6 disagree on MLS ordering, and the neutral-widget extraction has no owner (§5.6 item 4, §8, §9.6)
§9.6 says "NIP-29 and Buzz together, then MLS". The table lets WI-10 run in parallel with WI-9 (both depend only on WI-8). Both items need the "neutral" new-group shell and poll widgets extracted. Those widgets currently sit in the NIP-29/group UI, and both `gh-group-ui.c` and `gh-poll-ui.c` branch on the backend enum (plan §4.2).

**Correction:** assign that extraction to WI-8, which already converts all 24 enum files, and state that WI-9 and WI-10 are parallel. Otherwise, add a WI-10 → WI-9 edge and keep §9.6.

### 4. High: there is no mechanism for one plugin to provide a service to another, but three planned edges need one (§5.2, §5.3, §5.6)
Under the plan:
- modules export only `peas_register_types` (§5.1, §5.8);
- service factories are registered by the host adapter (§5.2 `NostrPluginHost`);
- capability IDs name host services.

Yet the plan requires:
- Buzz to use a "narrow same-build managed-room extension" from NIP-29;
- MLS and Buzz to "consume media as an optional provider" (§5.6 items 3-5);
- WI-11 to come after WI-9 and WI-10. That ordering only works if media is a module-provided service that the already-extracted MLS and Buzz modules can consume; core cannot call module symbols.

Neither document says how a module publishes a service, how an optional consumer learns that a provider activated later or stopped first, or what a consumer holding a reference sees after the provider deactivates.

**Correction:** specify module-published services as part of the design:
- a descriptor declaration of provided capability IDs, for example `X-Nostr-Plugin-Provides`;
- registration during `activate`, revoked automatically before the provider's `deactivate`;
- `service-added` and `service-removed` notifications on the consumer's context;
- `CLOSED` errors after revocation, as for host services;
- dependency-first activation for required providers, and late binding for optional ones.

Whether this belongs in the `nostr-plugin` 1.0 ABI or only in Groundhog's private runtime is question Q1.

### 5. High: the v17 "dedicated migration step" cannot run in the current migration runner (§5.7)
- `GhStoreMigration` is `{ version, description, sql }` (`gnome/groundhog/src/store/gh-store.h:832-836`).
- `store_migrate()` wraps each entry in `BEGIN IMMEDIATE` and runs a static SQL string (`gh-store.c:1393-1418`).
- That happens after `store_configure()` has set `PRAGMA foreign_keys=ON` and read it back (`gh-store.c:1309`, `:1323`).
- `PRAGMA foreign_keys` is a no-op inside a transaction, so the plan's "disable FK enforcement before the transaction" cannot be written as a migration entry.

**Correction:** WI-8 changes the runner. Add a per-migration code variant, or pre- and post-transaction hooks, that:
- switches foreign keys off outside `store_begin`;
- runs `foreign_key_check` inside the transaction;
- restores foreign keys, then re-runs the existing read-back before the connection is handed off;
- keeps `G_STATIC_ASSERT(G_N_ELEMENTS(migrations) == GH_STORE_SCHEMA_VERSION)`.

Also, `store_migrate` takes no `GCancellable`. Either add one or drop "cancellation" from the v17 rollback triggers.

### 6. High: the table rebuild must also handle triggers owned by `messages`, not only the rebuilt tables' own objects (§5.7)
- `messages_admit_seq` and `messages_keep_read_marker` are triggers on `messages` that update `conversations` (schema v4, `gh-store-schema.c:309-320`). They are not "indexes, triggers and dependent schema objects" *of* the rebuilt tables.
- With SQLite's modern `ALTER TABLE … RENAME`, the whole schema is re-validated. A trigger that references the dropped `conversations` table during the drop/rename window can make the rename fail.
- `outbox` is referenced by `messages.outbox_id` and `outbox_events.outbox_id`.
- The v8 index `conversations_by_backend_key` must be recreated.

**Correction:** in the step, drop those triggers before `DROP TABLE conversations` and recreate them after the rename (or set `legacy_alter_table=ON` for the step only). Test the migration against the SQLite version inside each channel's SQLCipher.

### 7. Medium: the code answers the outbox-encoding question, and a simpler design removes an invariant (§5.7)
- Every writer binds `outbox.backend` from `GH_STORE_BACKEND_{NIP17,NIP29,MLS}` (`gh-store.h:295-297`), derived from the row's conversation (`gh-store-nip29.c:448-466`, `gh-store.c:3470-3478`). There is no distinct encoding to audit.
- The column has no CHECK constraint and no index (`gh-store-schema.c:77`). It is pure denormalization.

**Correction:**
- Drop `outbox.backend` in v17 (`ALTER TABLE outbox DROP COLUMN backend`, which needs SQLite 3.35 or later in every shipped SQLCipher).
- Join `conversations` in `gh_store_outbox_list_unfinished` (`gh-store.c:3821`) and the resume read (`:3887`).

This removes the outbox rebuild and the "enforce agreement on every create/read/resume path" rule. If the column is kept, enforce agreement in the schema with a composite foreign key to a `UNIQUE(id, backend_id)`, not per code path.

### 8. High: a persisted, derived room-key encoding defeats `(backend ID, room ID)` scoping (§5.6 "Backend dispatch", §5.7, §9.5)
`CONVERSATION_ROOM_SQL` (`gh-store-reactions.c:17-18`, duplicated at `gh-store.c:2939-2940`) is `CASE WHEN c.backend = 3 THEN 'mls:' || c.backend_key ELSE c.backend_key END`.

- NIP-17 and NIP-29 share an unprefixed namespace.
- The resulting string is persisted in `reactions.room_id`, `pending_reactions.room_id` and `reaction_tombstones.room_id` (v7/v8). It is also used to resolve rooms (`gh-store-reactions.c:30-45`, `gh-store-buzz.c:185`).
- Other numeric literals sit outside the 24-file enum inventory: `backend = 3` in `gh-store-media.c:332`, `:445`, and `SELECT id,backend` in `app/gh-message-policy.c:464`.

The plan's planned test, "the same local room ID under two providers", cannot pass while this encoding stands.

**Correction:**
- Add these SQL sites and the persisted `room_id` columns to the WI-0 inventory and the WI-8 scope.
- Choose one:
  - migrate the persisted keys to a backend-scoped form in v17; or
  - restrict reaction buffering and tombstones to the bundled backends with fixed prefixes, and make admission reject a third-party room key that collides.

See Q4.

### 9. High: the public backend contract has no durable-send path, so retained pending rows cannot be resumed (§5.6 backend contract, §5.7 "Absent or disabled backend")
- `send_async` returns an operation ID "on durable queue acceptance", and completion flows through the existing outbox "for bundled providers".
- A public provider has no outbox API, no "deliver this pending op" operation, and no resume hook at `start_account`.
- §5.7 still requires a disabled backend's outbox rows to stay pending and resume after re-enable.

**Correction:** either:
- add to `groundhog/backend@1` a core outbox service (enqueue an opaque bounded payload, report status) and a provider `deliver_async(op)` that core calls on start and on retry; or
- state that public providers in `@1` have no durable outbox, so `send` is attempt-and-report and core never stores their rows.

This is question Q2.

### 10. Medium: the async pre-conversion is broader than `query_events`, and the plan does not say how it lands while the old API is still in use (§5.5 "Service adapters", WI-3)
- The following legacy calls are all synchronous: `query_events` (22 call sites), `get_event_by_id` (3; `gnostr-plugin-api.h:1033`), `store_data` (5; `:1085`), `load_data` (7; `:1102`) and `delete_data` (3).
- All of them become async in the new ABI (`lookup_async`, `get/put/remove_async`).
- The old API has no async forms. "Converted to async; old API still in use" therefore requires a temporary plugin-local wrapper. It must complete via an idle callback or a worker, never inline, to honour §5.4, and WI-4 deletes it.

**Correction:**
- Name all five functions in WI-3, specify that wrapper, and delete it in WI-4.
- Call out callers inside synchronous UI factories (`create_panel`, `create_settings`). They must render a placeholder, then populate.

### 11. Medium: the event-store query contract can return a silently truncated result (§5.2 `NostrPluginEventStore`)
"Queries are bounded by host policy", but there is no limit parameter, truncation flag or error. Meanwhile the relay query contract forbids "an apparently complete empty result". Current `query_events` callers get whatever nostrdb returns.

**Correction:** add a caller limit with a host ceiling, plus a `truncated` indication in the result (or an error when the cap is hit), consistent with the relay rule. It is cheaper to do this before the 1.0 freeze.

### 12. Medium: no work item owns the account pre-close barrier, even though calls are account-scoped (§5.4, §7 risk 2, §8)
§5.4 requires a pre-close hook in `GhAccountStore`, together with the generation and epoch checks. No work item's "done when" includes them, and risk 2 gates only in WI-8 and WI-12. Calls (WI-6) already act for the account: they link `nostr_nip59_core` and `groundhog-account-relays` (`CMakeLists.txt:4210-4211`).

**Correction:** land the barrier and the account-runtime records in WI-5, since `GhPluginHost` owns them. Add an account-switch-while-ringing test to WI-6.

### 13. Medium: the privacy static check does not scan the new module directories (§5.7 "Schema and privacy checks", §6)
`tests/check_privacy.py` walks only `src` (plus `data/ui` and `data/agents`); see `:500`, `:598`, `:707`, `:842`, `:920`, `:1022`, `:1073`. The plan puts module registration and adapter translation units in new `gnome/groundhog/plugins/{calls,nip29,buzz,mls,media}/` directories, which the scan would never see. That contradicts "do not broaden privacy exemptions".

**Correction:** put module translation units under `src/` (for example `src/plugins/<module>/`), or extend the scanner's roots in WI-6 and add a self-test.

### 14. Medium: nothing in-tree exercises the public Groundhog contract (§5.6, §9.5)
All bundled providers use the private runtime, so `Groundhog::PluginContract` would be frozen at SOVERSION 1 with only unit fixtures behind it.

**Correction:** in WI-8, add a fixture backend module built only against the staged, installed `Groundhog::PluginContract`. It should exercise room projection, admission (each result code), send through the Q2 path, absent-provider display, and re-enable. This parallels WI-2's installed-SDK consumer.

### 15. Low: version and "done when" bookkeeping (§7, §8)
- The Groundhog 0.15.0 bump is assigned to WI-6. Per §7 ("first shipped host and plugin functionality"), WI-5 already ships the Plugins page, three schema keys and `--safe-mode`, so the bump should move to WI-5.
- Gnostr's `--safe-mode` appears in the §6 file row but not in WI-4's "done when".
- WI-7's "done when" omits safe mode, which §5.3 requires of every host.
- If WI-7 is kept, WI-12 ("packages on every channel") should depend on it, or should explicitly exclude Share and Seal.

## Questions that change design or order

- **Q1.** Are module-provided services (finding 4) part of the frozen `nostr-plugin` 1.0 ABI, or a Groundhog-private, same-build facility?
  - If they are in the ABI, they must be designed and tested in WI-1 before the freeze.
  - If they are private, WI-9 to WI-11 carry the design, and third-party modules can never extend one another.
- **Q2.** Do third-party Groundhog backends get a durable outbox in `groundhog/backend@1` (finding 9)? This decides whether v17's outbox must accept non-bundled `backend_id` values and whether WI-8 adds a delivery operation.
- **Q3.** Should `Groundhog::PluginContract` freeze at WI-8, or at the 0.15.0 release, after WI-9 and WI-10 and the fixture in finding 14 have exercised it? Freezing earlier blocks contract fixes the extractions might reveal.
- **Q4.** For reaction room keys (finding 8): migrate the persisted keys in v17, or restrict buffering to bundled backends? Migrating widens the v17 rebuild to the three reaction tables.
