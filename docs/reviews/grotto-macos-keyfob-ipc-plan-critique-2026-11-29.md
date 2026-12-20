# Critique: Grotto on macOS — serve Keyfob's IPC contracts (plan of 2026-11-29)

Date: 2026-11-29 · Reviews: `docs/plans/grotto-macos-keyfob-ipc-2026-11-29.md` (the plan) against the `## Generated Plan` section of `Keyfob/prompt-exports/oracle-plan-2026-11-29-144601-plan-grotto-macos-ke-230f.md` (the export) and the code.

## Context and scope

What this covers, as requested: content the plan dropped or weakened from the export; under-specified seams and contradictions; details the code disproves; requirements absent from both documents; and questions that would change the design. The corrections listed in plan §10 are treated as intended, except where finding 9 challenges one. The code checks stay within the named seam: `signer_service_g.c`, `signer_caller.c`, `grotto_control.c`, `main_daemon.c`, `approval-controller.c`, `main_app.c`, `signer_approval_service.c` and `signer_nip5f.c`, plus the packaging files those depend on.

Severity: **blocker** means the design cannot be built as written; **should-fix** means a wrong or missing specification that will cause rework or a defect; **note** means minor.

## Verdict on the §4.6 ranking

**The ranking is correct.** Peer-to-peer GDBus would remove every bus-daemon feature the service and GUI rely on:

- **Singleton by name ownership.** `g_bus_own_name` and the NAME_TAKEN exit (`main_daemon.c:343`, `:122-153`); the bunker starts only for the name owner (`:109-120`).
- **Approver summoning and pinning.** `StartServiceByName` (`signer_service_g.c:95-102`); synchronous `NameHasOwner` and `GetNameOwner` approver checks (`:61-73`, `:182-205`).
- **Per-connection cleanup.** Driven by `NameOwnerChanged` (`signer_service_g.c:744`). Rate tables, `typed_senders` and the caller cache are all keyed by unique sender name (`:44-58`, `:129`; `signer_caller.c:665-690`).
- **Caller identity.** `identify()` uses `GetConnectionCredentials` and `GetConnectionUnixProcessID` (`signer_caller.c:540-615`); Control1 uses `signer_caller_identify_fresh` on the sender (`grotto_control.c:372`).
- **GUI signal and name matching.** Signal subscriptions filter on the well-known sender `org.nostr.Signer`, which only a bus daemon resolves (`approval-controller.c:1402-1405`; `main_app.c:577`). The name watches (`approval-controller.c:1416`; `main_app.c:579`) would never fire on a peer link.
- **GUI uniqueness and other session-bus users.** `GApplication` uniqueness with `HANDLES_OPEN` (`main_app.c:849`), plus session-bus use in `accounts_store.c`, `secret_store.c`, `home-model.c`, `grotto-profile-service.c`, `ui/signer-window.c`, `ui/onboarding-assistant.c` and `ui/page-identity-detail.c`.

So the plan's word "refactor" understates the peer-to-peer fallback, if anything. However, the chosen route is under-specified in ways that matter more than the ranking: findings 1–5. A third option that removes the carried patch is named in finding 6.

## Findings

### 1. Two activation authorities for one singleton daemon — **blocker**

- **Evidence:** §4.6 places an `org.nostr.Signer` activation file in the private bus's service directory. The source template runs the daemon directly (`apps/grotto/data/org.nostr.Signer.service.in:2-3`: `Exec=…/grotto-daemon`). GDBus method calls auto-start by default, so the GUI's first call would make `dbus-daemon` spawn `grotto-daemon` as its own child. §4.7 meanwhile makes launchd the on-demand owner through `MachServices`, and the listener may start only after name ownership.
- **What goes wrong:** a bus-spawned daemon is not the launchd job, so it cannot check in to the job's Mach port. Under §4.7 ("listener initialization failure is fatal in native mode") it exits. If it wins the name first, the launchd-spawned daemon gets NAME_TAKEN and exits 1 (`main_daemon.c:122-153`). With `KeepAlive.SuccessfulExit=false` and `ThrottleInterval 10` (`org.nostr.Grotto.daemon.plist:48`), that becomes a restart loop while the XPC client waits.
- **Correction:** make launchd the only authority that starts the daemon.
  - Leave `org.nostr.Signer` out of the control bus's activation directory.
  - Have the GUI trigger launchd before its first Signer call, either with an XPC lookup on the Mach service or with `launchctl kickstart`, and then wait for the name with its existing name watch.
  - Alternatively, use an Exec helper that kickstarts the job and stays alive until the name appears. Only do this after WI-0 shows that `dbus-daemon` accepts a helper that does not own the name itself.
  - Add this to WI-0's "done when" and to WI-4.

### 2. Moving to on-demand activation silently takes the NIP-46 bunker offline at login — **should-fix**

- **Evidence:** today `RunAtLoad` (`org.nostr.Grotto.daemon.plist:32`) keeps the daemon running from login, and the bunker answers relays from `on_name_acquired` (`main_daemon.c:109-120`). §4.7 replaces `RunAtLoad` with Mach on-demand activation. The export says the same ("on-demand activation rather than unconditional login startup").
- **What goes wrong:** the bunker would answer only after some local client happened to look up the Mach service. Neither document mentions this.
- **Correction:** keep `RunAtLoad` together with `MachServices` (launchd supports both on one job), or make on-demand startup conditional on no bunker being configured. Either way, state the bunker's availability explicitly and add "bunker reachable after login with no local client" to §8.4. See Question 1.

### 3. The dbus patch has no build owner, and the precedent cited for it does not apply — **blocker**

- **Evidence:** `cmake/NostrdbPatches.cmake:1-30` copies a vendored submodule's sources into a build overlay and patches them for a CMake target. `third_party/` contains only `nostrdb`, `nsync` and `patches`. There is no dbus source, no dbus build, and no launchd-enabled build configuration. `bundle-gtk.sh` copies prebuilt Homebrew dylibs; it does not build anything.
- **What goes wrong:** "the patch lives under `third_party/patches/` following the nostrdb precedent" (§4.6, §10) does not give you a patched `dbus-daemon`. Nothing in §5 or §7 covers pinning the dbus source (submodule, or a tarball with a hash), its build system and dependencies (meson or autotools, plus expat), building with launchd support, install-name fix-ups for `libdbus-1` and `libexpat`, separately signing `dbus-daemon` and its helper, or a configure-time failure when the toolchain is missing (`AGENTS.md:101-103`).
- **Correction:** add an explicit dependency work item ahead of WI-0(c) — or make it part of WI-0 — with those deliverables, and correct the §10 row. This is also where the cost of the chosen route sits. Weigh it against finding 6.

### 4. Two separate activation changes leave the GUI's environment unspecified — **should-fix**

- **Evidence:**
  - The export activates the GUI through the bundle launcher. The plan (§4.6) switches to "the real GUI executable", and §10 does not record that change.
  - The launcher sets `DYLD_FALLBACK_LIBRARY_PATH`, `XDG_DATA_DIRS`, `GSETTINGS_SCHEMA_DIR`, `GIO_MODULE_DIR`, the GdkPixbuf loader variables and `FONTCONFIG_FILE`, then runs `exec "${CONTENTS}/MacOS/grotto"` (`bundle-gtk.sh:426-475`). `CFBundleExecutable` is the Mach-O itself (`Info.plist.in:15-16`).
  - The GUI calls `g_settings_new("org.nostr.Grotto")` during startup (`main_app.c:588`). GSettings aborts if the schema cannot be found.
  - The daemon plist sets `GSETTINGS_SCHEMA_DIR` for the daemon only (`org.nostr.Grotto.daemon.plist:66-67`).
- **Why this matters:** a bus-activated GUI inherits the control-bus agent's environment, not a launcher's.
- **The plan's reasoning is also wrong.** It rejects the launcher because of the approver path. But the launcher uses `exec`, so the PID the bus reports is already the Mach-O, and the path, device/inode and code checks pass either way.
- **Correction:** pick one, and record it in §10:
  - keep the launcher in `Exec=` (approver identity is unchanged by the `exec`); or
  - have `grotto_macos_runtime` set the GLib/GTK variables at the top of `main()`, before any GIO use, and add those variables to the control-bus plist. `DYLD_*` cannot be set from inside the process, so this relies on `fix_framework_paths` having rewritten every install name.

  Add "GUI started by bus activation with an empty environment renders and reads its settings" to §8.3.

### 5. Daemon behaviour when the control bus is missing or lost is undefined — **should-fix**

- **Evidence:**
  - Losing the name or connection already exits 1 and logs NAME_TAKEN even when the connection merely dropped (`main_daemon.c:122-153`).
  - `on_approval_change` blocks the owner thread for up to 5 s on each synchronous bus call (`signer_service_g.c:61-73`, `:182-205`).
  - `identify()` does the same twice per caller (`signer_caller.c:540-615`).
  - §8.3 lists "control bus unavailable" and "listener start failure" as test cases with no expected outcome.
- **Correction:** specify the following.
  1. If the control bus is unreachable at startup, the daemon exits non-zero with a distinct NO_CONTROL_BUS diagnostic, so launchd throttling is visible and is not reported as NAME_TAKEN.
  2. If the control bus is lost mid-run, the daemon follows the single shutdown path, so in-flight XPC calls get a 499/503 reply before invalidation rather than a bare interruption.
  3. Bound the restart loop. If a queued Mach message cannot be served, it must not keep respawning the daemon forever.
  4. Fix the expected results of those §8.3 cases.

### 6. An unconsidered option removes the carried patch while keeping every bus semantic — **should-fix (alternative to evaluate in WI-0)**

- **Evidence:** the patch exists only so that approvers can be attested (§4.6). Ordinary macOS clients are meant to use XPC, not D-Bus.
- **The alternative:** bundle a stock `dbus-daemon` with stock launchd activation. On macOS, D-Bus callers stay unidentified (fail-closed, as §4.6 already requires when there is no PID). The GUI's approver status is then proven over a side channel:
  1. The GUI connects to a daemon-owned 0700 Unix socket. GLib's `GSocket` gives the daemon `LOCAL_PEERPID`, and `getsockopt(LOCAL_PEERTOKEN)` gives it a real audit token (§3.10).
  2. The daemon checks the code signature by audit token and sends a one-time nonce.
  3. The GUI presents that nonce in a Control1 call from its unique bus name.
  4. The daemon binds that unique name to the approver role until `NameOwnerChanged`.

  Only the peer on the socket ever sees the nonce, so another process cannot claim the binding. This keeps name ownership, `StartServiceByName`, unique names, signal routing and `GApplication` intact; needs no patch and no source build (finding 3); and gives audit-token-bound GUI verification without private API.
- **Cost:** ordinary same-user D-Bus clients on macOS are prompted every time, where the patched bus would remember them as `exe:` principals. Plus a small handshake in `signer_caller.c` and `grotto_control.c`.
- **Correction:** add this to §4.6 as an option and decide it in WI-0 before committing to the patch. See Question 3.

### 7. `signer_gate_connection_closed` does not quietly detach — it delivers Cancelled replies synchronously and must run on the owner thread — **should-fix**

- **Evidence:**
  - `signer_approval_service_connection_closed` calls `signer_gate_cancel` for each of that connection's continuations, and marks single-caller requests `caller_disconnected` (`signer_approval_service.c:1668-1685`).
  - `signer_gate_cancel` → `complete_call` → the reply function runs immediately, on the same stack (`:459-464`, `:488-497`).
  - Every entry point asserts `owner_ok` (`:118`, `:1669`).
  - The plan's wording is "removes only that connection's replies" (§3.2, §4.7).
- **Correction:** state in §4.7 that:
  - NSXPC invalidation and interruption handlers, which run on NSXPC queues, only mark the connection closed and attach a source to the owner context. That source calls `signer_gate_connection_closed`.
  - The adapter's reply callback can be re-entered from inside that call. It must find the call record already marked closed, drop the reply block on the native queue without sending, and must not free the record that the current stack is still using.
  - Add a test: disconnect while two calls are pending → both records are released exactly once and nothing is sent.

### 8. Shutdown step 3 is redundant and records the wrong outcome — **should-fix**

- **Evidence:** `signer_approval_service_shutdown` already finishes every request with `Cancelled` / "signer stopped" and delivers each continuation's reply (`signer_approval_service.c:1725-1731`, `:465-476`). Cancelling XPC continuations first (plan §4.7 step 3; the export's step 3 too) goes through `connection_closed`. For single-caller requests that sets `caller_disconnected` and produces "request cancelled", so request history records a client disconnect rather than a signer stop. It also contradicts step 4's purpose ("so terminal outcomes are recorded").
- **Correction:** drop step 3. Order it as: stop accepting → stop listeners → `signer_approval_service_shutdown` (the XPC replies go out with 499 here) → invalidate native connections and drain → free.
- **Related seam:** the drain facility already has a natural signal. Each queued job holds a service reference (`:1295`), and its completion source releases it on the owner context (`:1287-1291`). Specify the drain as "outstanding-job count reaches zero, then notify on the owner thread", not a new polling query.
- **Bound the drain.** A backend worker can block inside the Keychain while macOS shows an access prompt. launchd sends SIGTERM and then SIGKILL after `ExitTimeOut`, which defaults to 20 s. The plan's drain has no bound. Set the plist's `ExitTimeOut` and define what happens when the drain overruns it.

### 9. Challenge to a §10 correction: "a bus daemon can relay only a PID" — **should-fix**

- **Evidence:** the plan is already carrying a private patch to `dbus-daemon`. Since `LOCAL_PEERTOKEN` is a public socket option (§3.10, `sys/un.h:89-93`), that same patch can capture the peer's audit token when a connection is accepted and return it from `GetConnectionCredentials` under a vendor-prefixed key. The credential dictionary is extensible, and unknown keys are ignored. The daemon could then use `SecCodeCopyGuestWithAttributes(kSecGuestAttributeAudit)` for the GUI and close the PID-reuse window for approver checks.
- **Correction:** if the patch route survives finding 6, add "audit token" to its four-point specification (§4.6). Change the §10 row's reason to "stock dbus relays only a PID". Remove the claim that the PID-reuse residual cannot be avoided for privileged checks.

### 10. Re-resolving the caller on every invocation does not bind to the process that connected — **should-fix**

- **Evidence:** `signer_caller_for_peer` compares start times only around its own reads (`signer_caller.c:633-655`). §4.5 captures `processIdentifier` when the connection is accepted and re-resolves on each call. Suppose a message is queued, the peer exits, and the PID is reused before resolution runs. That call is then attributed to whichever process now has the PID.
- **Correction:** record the peer's start time when the connection is accepted. On each invocation, require `proc_start_time(pid)` to equal it, and treat a mismatch as unidentified. This needs a small API addition, for example an `expected_start` argument or a `signer_caller_for_peer_bound()` variant. Add it to the §5 rows for `signer_caller.c`/`.h` and to the WI-1 tests. This narrows the residual risk that §4.5 describes without using private API.

### 11. The private-bus address overrides the libsecret test topology the repository requires — **should-fix**

- **Evidence:** `AGENTS.md:153-155` requires macOS smoke builds to use `NIP55L_SECRET_BACKEND=libsecret`, with a throwaway Secret Service on a private session bus (`nips/nip55l/CMakeLists.txt:63-76`). §4.6 has both the daemon and the GUI set `DBUS_SESSION_BUS_ADDRESS` themselves before any GIO use, and §8.3 runs with inherited bus variables unset. libsecret would then look for `org.freedesktop.secrets` on the control bus.
- **Correction:** specify which address wins:
  - in a keychain build, the runtime always uses the control bus;
  - in a libsecret build, either run the throwaway Secret Service on the control bus, or give the runtime helper a single build-time-gated test address. Not a production environment bypass.

  Add this to WI-4 and WI-7.

### 12. With SecureSocketWithKey, the address and permission properties in §4.6 no longer hold — **should-fix**

- **Evidence:** §4.6 fixes the socket under `~/Library/Application Support/Grotto/runtime/` with a validated 0700 directory, and has the runtime helper render an absolute path. It also leaves `SecureSocketWithKey` open as a WI-0 outcome. That launchd option creates a random socket path that launchd chooses itself and publishes the key into the user domain's environment, so neither property survives.
- **Correction:** make the WI-0 outcome a fork with consequences written down:
  - **fixed path:** the properties in §4.6 stand;
  - **SecureSocketWithKey:** `grotto_macos_runtime` must discover the address from the published key, the directory-validation requirement is replaced by launchd's own guarantees, and the "no change to the user's global environment" property is restated to say a Grotto-specific variable is added.

### 13. Threading detail: no dedicated Foundation thread, and never the main dispatch queue — **note**

- **Evidence:** NSXPC delivers on its own queues and accepts replies from any queue. The daemon's main thread runs a `GMainLoop`, which never drains `dispatch_get_main_queue()`. The owner is a specific `GThread` (`signer_approval_service.c:165`). The existing transports post to the default context with an explicit source (`signer_nip5f.c:106-110`), and the approval service does the same (`signer_approval_service.c:1287-1291`). The plan's dispatch rule matches all of this.
- **Correction (simplification):** use one serial `dispatch_queue_t` for native lifecycle and reply work instead of "a dedicated Foundation thread" (§4.1 #4, §4.7). State explicitly that no adapter, Security-framework or NSXPC configuration may target the main queue.

### 14. Pause on screen lock does nothing on macOS, and the plan doesn't say so — **note**

- **Evidence:** the GUI watches `org.gnome.ScreenSaver` and `org.freedesktop.Notifications` on the same bus (`approval-controller.c:1407-1415`). Neither will ever exist on the control bus, so the `pause-on-screen-lock` setting (`main_app.c:472-477`) has no effect. `signer/session-lock` is in the §8.2 regression list, but only Linux runs it.
- **Correction:** add a sentence to §6 and the macOS docs that the setting is unsupported on macOS, or file a follow-up to feed it from macOS's lock notifications. No change in scope.

### 15. Export content dropped or generalised by the plan — **note**

- **Rollback guard dropped.** The export's rollback rule "never restore unsafe broad legacy grants" is missing from the plan's §6 rollback bullet. Restore it.
- **NIP-5F docs consequence dropped.** The export's "update NIP-5F lifecycle documentation if export/shutdown API wording changes" is gone. The §5 row that splits `signer_service_g.c` shutdown affects the ordering contract in `nip55l_nip5f.h:11-14`, so add `nips/nip55l/include/nip55l_nip5f.h` to §5 as "documentation, if the shutdown split changes wording".
- **Unread-files list incomplete.** The export's "inspect actual service-target declarations before editing" for `nips/nip55l/CMakeLists.txt` is missing from §5's list of files not read in full. Add it, because WI-1 adds an ARC Apple source to that target.
- **Packaging edits generalised.** The export's "remove misleading POSIX/Mach comments" (entitlements) and "obsolete … version instructions" (README) became general wording. Keep them specific.
- **WI-0 scope narrowed.** The export's prerequisite step included "inspect packaging and GUI/control call sites". WI-0's key files omit the GUI call sites and `bundle-gtk.sh`. Given findings 1 and 4, add them.

## Questions that would change the design or the order of work

1. **Must the NIP-46 bunker be online from login on macOS?** Yes means keep `RunAtLoad` (finding 2), and activation authority (finding 1) is simpler. No means on-demand activation, and the doc change in finding 2.
2. **Is launchd or the control bus the authority that starts the daemon?** This decides the activation files in the WI-4 packaging and the GUI's first-contact path (finding 1). It must be settled in WI-0.
3. **Is it acceptable for ordinary same-user D-Bus clients on macOS to stay unidentified?** Native clients are meant to use XPC. Yes makes the unpatched-bus handshake (finding 6) viable, and drops the dependency item from finding 3 and the patch from the critical path. No keeps the patch, and finding 9 then applies.
4. **Will release builds use only the Keychain backend?** This decides how much of finding 11 is production design and how much is test-only.
5. **Ship a Homebrew-built `dbus-daemon` binary, or build it from pinned source?** Only relevant if the patch survives. A patch implies a source build, which is the size of WI-0(c) and of the bundle work.
