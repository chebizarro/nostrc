# Grotto on macOS: serve Keyfob's IPC contracts — Plan

Date: 2026-11-29 · Status: **superseded** · Scope: planning only; no code has been changed.

> **Superseded.** The direction changed after this was written: Grotto for macOS will be a native Swift app built on Keyfob's XPC signer, not the GTK app serving Keyfob's contract. The current plan is `Docs/plans/grotto-macos-native-2026-11-29.md` in the Keyfob repository. This document is kept for its platform research (§3.10) and its analysis of Grotto's gate.

Path convention: paths prefixed `Keyfob/` are in the sibling Keyfob repository; every other path is relative to the nostrc repository root. "SDK" means the macOS SDK headers installed with Xcode on the planning machine (MacOSX 27.0).

> **Unconfirmed assumption that shapes this whole plan.** "Use the IPC methods implemented in Keyfob" is read as: Grotto **serves** Keyfob's client-facing IPC contract on macOS and keeps custody of its own keys. Grotto is itself a signer, so the other reading — Grotto **delegates** custody and signing to the Keyfob app — is a different project. The question was asked during planning and not answered. §4.9 states what delegation would additionally require, and Open Question 1 keeps it visible.

## 1. Goal

Make the macOS build of Grotto (`apps/grotto`: the GTK signer app plus `grotto-daemon`) reachable by local macOS client apps through the Apple-native IPC contract Keyfob defines — the two-method `KeyfobXPCProtocol` (`sign`, `getPublicKey`) — published from a per-user launchd Mach service, rather than depending on the D-Bus `org.nostr.Signer` surface, which has no bundled session bus and no caller attestation on macOS.

Every request must be decided by Grotto's existing NIP-55L gate, permissions store, and approval UI. No cryptography, grant storage, or approval policy is duplicated in the new transport.

## 2. Summary of the approach

- An Objective-C adapter inside `grotto-daemon` hosts `NSXPCListener(machServiceName: "org.nostr.Grotto")` and exports a protocol that is selector- and type-compatible with Keyfob's.
- Each XPC peer becomes the same `exe:<path>` principal Grotto already uses for Unix-socket callers. The caller-supplied `clientBundleID` and `originHint` are display labels only.
- Requests are marshalled to the gate's owner thread and submitted through `signer_gate_submit_full()`; results and errors are converted to Keyfob's shapes.
- The gate raises approval prompts, and the GTK app answers them, over D-Bus. The macOS bundle therefore gains a private, launchd-activated control bus so that code keeps working unchanged.
- Stock `dbus-daemon` cannot attest a peer process on macOS, so today any same-user process may answer an approval. That fallback is removed. The GTK app instead proves it is the approver once per connection, through a one-time token handed out over a daemon-owned Unix socket where the kernel supplies a real audit token.
- launchd is the only thing that starts the daemon, and it keeps starting it at login so the NIP-46 bunker stays online.
- Keyfob's URL-plus-callback, Universal Link, App Intent, and Safari-extension surfaces are out of scope (§4.8).
- No production change is required in Keyfob. A documentation correction there is optional.

This is a transport addition plus macOS runtime packaging work, not a rewrite of Grotto's policy or UI.

## 3. Current state

### 3.1 What Grotto is

- A signer, not a signer client: a GTK 4 / libadwaita app (`grotto`) and a background daemon (`grotto-daemon`) that owns keys and serves requests (`apps/grotto/ARCHITECTURE.md:5-36`).
- A C project: `project(grotto VERSION 0.1.3 LANGUAGES C)` (`apps/grotto/CMakeLists.txt:2`). The daemon and bunker build only when the `nostr_nip55l_service` and `nostr_nip5f_core` targets exist (`apps/grotto/CMakeLists.txt:333`); `ENABLE_TCP_IPC` defaults OFF (`:334`). Daemon sources are `daemon/main_daemon.c daemon/uds_sockd.c daemon/ipc.c` (`:358`), linked against `nostr_nip55l_service nostr_nip5f_core nip04` (`:368`). Control1 lives in the static `grotto_control_core` (`:349-353`), whose interface XML is embedded from `gnome/grotto-panels/data/org.nostr.Grotto.Control1.xml` (`:337-345`).
- Objective-C is already enabled at the repository root for Apple (`CMakeLists.txt:6-8`), and `apps/gnostr` is the build precedent for ARC `.m` glue in a GTK app (`apps/gnostr/CMakeLists.txt:483-492`: `gnostr-menubar-macos.m`, `gnostr-macos-activation.m`, `desktop_notify_macos.m`, compiled with `-fobjc-arc`). Grotto has no Objective-C, Swift, or XPC code today.

### 3.2 Ownership and request flow in the daemon

1. `main()` owns the bus name with `g_bus_own_name` on the session bus (`apps/grotto/daemon/main_daemon.c:270`, `:343-344`).
2. `on_bus_acquired()` (`main_daemon.c:46`) calls `signer_export()` (`:54`), which creates the generated D-Bus skeleton and the singleton `SignerApprovalService` (`nips/nip55l/src/glib/signer_service_g.c:696`, `:741`), subscribes the D-Bus approval observer (`:742`), and subscribes to `NameOwnerChanged` for per-connection cleanup (`:743-746`).
3. It then applies `--no-approval-ui`, constructs `GrottoControl` on the same connection (`main_daemon.c:63`; `apps/grotto/daemon/grotto_control.h:11-12`) and the `BunkerService` (`:70`).
4. Only then may the optional NIP-5F listener start, and only if `NOSTR_SIGNER_ENDPOINT` (or legacy `NOSTR_SIGNER_SOCK`) is set (`main_daemon.c:83-98`).
5. `on_name_acquired()` starts the bunker, so only the name owner answers NIP-46 relays (`main_daemon.c:109-120`).

If no bus is reachable the daemon logs `NO_BUS` and cannot serve (`main_daemon.c:137`). Losing the name or the connection exits non-zero through `on_name_lost` (`:122-153`). Cleanup is written twice, there and after the main loop (`:360-369`).

The shared operation path is:

**transport input → `SignerCaller` → `signer_gate_submit_full()` / `signer_approval_service_submit()` → selector resolution → permission evaluation → optional pending approval → serialized backend execution → owner-thread completion → transport reply.**

Reusable pieces the new transport must use rather than re-implement:

- `SignerCaller` — the authorization principal (`nips/nip55l/src/glib/signer_caller.h:62-75`).
- `signer_caller_for_peer(label, have_uid, uid, pid, pidfd)` — resolves kernel-reported uid/pid to the existing principal shapes (`signer_caller.h:101-113`).
- `SignerGateContext` — transport plus untrusted display metadata (`nips/nip55l/src/glib/signer_gate.h:35-50`).
- `SignerApprovalService` — owns permissions, pending requests, prompt joining, deadlines, cancellation, pause generation, and backend execution (`nips/nip55l/src/glib/signer_approval_service.h:19-74`).
- `SignerGateReplyFn` — exactly-once reply with a typed error name, message, and result string; may run before submit returns (`signer_gate.h:53-57`).
- `signer_gate_connection_closed(conn_key)` — ends one connection's outstanding calls (`signer_gate.h:75`; `signer_service_g.c:417`). It is not a silent detach; see §3.3.
- `nips/nip55l/src/glib/signer_nip5f.c` — the working example of owner-context dispatch (`:104-110`), peer-principal construction (`:155`), and `npub`→hex conversion (`:231-233`).

Permissions are evaluated by `SignerPermissions` inside the approval service. Two files exist on disk — legacy `gnostr/signer-grants.ini` and scoped `gnostr/signer-permissions-v2.ini` (`apps/grotto/DAEMON_DEPLOYMENT.md:134-135`). The adapter must use the evaluator and never read either file.

### 3.3 Threading and mutation constraints

- `SignerApprovalService` records its creating `GThread` and checks it (`nips/nip55l/src/glib/signer_approval_service.c:60`, `:118`, `:165`). Apart from reference counting, its API must be called on that exact thread — owning the same `GMainContext` from another thread is not enough.
- Backend work runs on a one-worker pool (`:170`) under a shared `backend_lock` (`:1243`). Each queued job holds a service reference (`:1295`), and its completion is always delivered as an idle source attached to the owner context, which releases that reference (`:1287-1291`).
- Existing transports deliberately avoid `g_main_context_invoke*()` because it can run inline on the calling thread when the context is momentarily unowned (`signer_nip5f.c:104`; `signer_approval_service.c:1287-1288`).
- Submission can reply synchronously (invalid input, paused, stopped). Adapter call state must therefore exist before `submit` is called.
- `signer_approval_service_connection_closed()` must run on the owner thread (`:1668-1669`). It calls `signer_gate_cancel()` for each of that connection's continuations, which invokes the transport's reply function **immediately, on the same stack**, with `Cancelled` (`:459-464`, `:488-497`), and marks single-caller requests `caller_disconnected` (`:1680-1685`).
- `signer_approval_service_shutdown()` already finishes every request with `Cancelled` / "signer stopped" and delivers every continuation's reply (`:1725-1731`).
- Bounds enforced by the gate: argument size 1 MiB (`:769`), approval wait 300 s unless a shorter deadline is given (`:774-776`; `signer_gate.h:46`).

### 3.4 Existing client-facing transports

| Transport | Where | Notes |
|---|---|---|
| D-Bus `org.nostr.Signer` | XML `nips/nip55l/dbus/org.nostr.Signer.xml`; service `signer_service_g.c` | Primary surface today. |
| NIP-5F Unix socket | `apps/grotto/daemon/uds_sockd.c:18-32` → `nip55l_nip5f_start` (`nips/nip55l/include/nip55l_nip5f.h:24`); protocol library `nips/nip5f/` | Opt-in. Must start after `signer_export()` because prompts are raised through the exported bus service (`nip55l_nip5f.h:11-14`). Methods: `get_public_key`, `list_public_keys`, `sign_event`, `nip44_encrypt`, `nip44_decrypt` (`signer_nip5f.c:183-194`). Only peers of the daemon's uid are accepted (`nip55l_nip5f.h:8-9`). |
| TCP, loopback, token-authenticated | `apps/grotto/daemon/ipc.c` under `GNOSTR_ENABLE_TCP_IPC` | Off by default. Served as an unidentified caller through `nip55l_nip5f_serve_unidentified[_full]` (`nip55l_nip5f.h:27-37`): prompted every time, nothing remembered. |
| Browser native messaging | `apps/grotto/native-host/` | Length-prefixed JSON on stdio; forwards NIP-07 to `org.nostr.Signer` over D-Bus and asserts the page origin. |
| NIP-46 bunker | `apps/grotto/src/bunker_service.c` | Relay transport through the same gate. |

`org.nostr.Signer` methods (`org.nostr.Signer.xml`): `CallWithContext` (:70), `RequestPermissions` (:108), `EnableTypedApprovalErrors` (:113), `GetPublicKey → npub` (:114), `GetPublicKeyForApp` (:119), `SignEvent(eventJson, identity, app_id) → signed_event` (:131), `NIP04Encrypt/Decrypt[ForApp]` (:137-161), `NIP44Encrypt/Decrypt[ForApp]` (:163-187), `NIP44Encrypt/DecryptB64[ForApp]` (:195-219), `DecryptZapEvent` (:221).

Gate operations are at `signer_gate.h:9-28`; transports at `:30-33` (`DBUS`, `NIP5F`, `NIP46`, `MANAGEMENT`).

Typed errors, all under `org.nostr.Signer.Error.` (`nips/nip55l/include/nip55l_dbus_errors.h:5-24`): `PermissionDenied`, `RateLimited`, `ApprovalDenied`, `ApprovalTimedOut`, `NoApprovalAgent`, `IdentityChanged`, `InvalidInput`, `Paused`, `Cancelled`, `Internal`, `NoKeyConfigured`, `NotFound`, `InvalidConfig`.

### 3.5 Caller identity today

- A principal comes from what the transport attests, never from an argument (`signer_caller.h:3-15`). Shapes: `flatpak:<id>`, `app:<id>;exe:<path>`, `snap:<name>;exe:<path>`, `exe:<path>`, or a web origin asserted by an installed browser bridge.
- **D-Bus on macOS is unattested.** The bus reports only a uid, so `identify()` marks same-user callers `unattested` (`nips/nip55l/src/glib/signer_caller.c:582-591`), their principal becomes `claimed:<app_id argument>`, and `signer_caller_is_approver()` returns TRUE for them (`:383-387`) — any same-user process may answer approvals (`signer_caller.h:27-31`).
- **A Unix socket on macOS is attested.** The NIP-5F server reads `getpeereid` and `LOCAL_PEERPID` (`nips/nip5f/src/core/sock_server.c:66-73`); `signer_caller_for_peer` resolves the executable with `proc_pidpath` (`signer_caller.c:474-481`) and compares the process start time before and after its own reads (`:633-655`), yielding the same `exe:<path>` shape so grants are shared across transports. The documented residual risk is PID reuse when no pidfd exists (`signer_caller.h:106-111`).
- `proc_pidpath()` followed by `stat(path)` identifies the file currently at that path; it does not prove the running image's code signature.
- Roles: approvers and origin bridges are matched by installed path plus device/inode (`signer_caller.h:120-127`), configured at build time from the CMake cache variables `NIP55L_APPROVAL_UI_PATHS` (default `${CMAKE_INSTALL_FULL_BINDIR}/grotto`) and `NIP55L_ORIGIN_BRIDGE_PATHS`, which feed the compile definitions `NIP55L_APPROVER_PATHS` and friends (`nips/nip55l/CMakeLists.txt:214-239`). Test builds honour `NOSTR_SIGNER_TEST_*` overrides when `NIP55L_TEST_TRUST_ENV` is on (`:245-251`). `signer_caller_is_manager()` returns FALSE on every non-Linux platform (`signer_caller.c:367-369`).
- Control1 uses both roles: approver-gated calls at `apps/grotto/daemon/grotto_control.c:372-373`, manager-or-approver at `:770-776`.

### 3.6 Approval and control depend on a bus daemon

- `on_approval_change()` emits `ApprovalRequested` on the bus (`signer_service_g.c:182-205`).
- `approver_present()` checks `NameHasOwner` synchronously (`:64-73`); `approver_summon()` starts the GTK app with `StartServiceByName` (`:95-102`), using the activation file `apps/grotto/data/org.nostr.Grotto.service.in` (`Exec=…/grotto --gapplication-service`).
- Per-connection cleanup is driven by `NameOwnerChanged`, and caches are keyed by unique sender name (`:743-746`).
- Caller identity uses `GetConnectionCredentials` on the bus (`signer_caller.c`, `identify()`), and Control1 identifies its sender the same way (`grotto_control.c:372`).
- The UI recovers missed notifications with `ListPendingRequests`. `GrottoControl` requires a `GDBusConnection` (`grotto_control.h:11-12`). `signer_gate_submit_full()` cannot work before `signer_export()` has created the singleton.
- The GTK app subscribes to signals filtered on the well-known sender `org.nostr.Signer` and watches that name (`apps/grotto/src/approval-controller.c:1401-1417`; `apps/grotto/src/main_app.c:577-580`), is a `GApplication` with `HANDLES_OPEN` (`main_app.c:849`), and reaches the session bus from many other files (`accounts_store.c`, `secret_store.c`, `home-model.c`, `background.c`, `grotto-profile-service.c`, `ui/signer-window.c`, `ui/onboarding-assistant.c`, `ui/page-identity-detail.c`).
- The app also watches `org.gnome.ScreenSaver` and `org.freedesktop.Notifications` on that bus (`approval-controller.c:1407-1415`), which drive the `pause-on-screen-lock` setting (`main_app.c:472-477`).

Consequence: an XPC listener alone would give macOS an endpoint with no reliable way to show or answer an approval, and removing the bus daemon would remove name ownership, activation, sender identity, and signal routing all at once.

### 3.7 macOS packaging today

- Bundle id `org.nostr.Grotto`, `CFBundleExecutable` `grotto` (the Mach-O), minimum macOS 11.0 (`apps/grotto/packaging/macos/Info.plist.in:6-7`, `:15-16`, `:37-38`). `CFBundleURLTypes` registers `nostr` and `bunker` (`:64-82`).
- Bundle targets `macos-bundle`, `macos-dmg`, `macos-dmg-signed` behind `BUILD_MACOS_BUNDLE`, all driving `packaging/macos/create-dmg.sh` and depending on the app and `grotto-daemon` (`apps/grotto/CMakeLists.txt:727` onward).
- `bundle-gtk.sh` copies prebuilt Homebrew libraries, GIO modules, and schemas (`:178-229`) and writes `grotto-launcher`, a shell script that exports `DYLD_FALLBACK_LIBRARY_PATH`, `XDG_DATA_DIRS`, `GSETTINGS_SCHEMA_DIR`, `GIO_MODULE_DIR`, the GdkPixbuf and GTK path variables, and `FONTCONFIG_FILE`, then runs `exec "${CONTENTS}/MacOS/grotto" "$@"` (`:426-475`). `create-dmg.sh` signs (`:434-466`). Nothing in the packaging builds a dependency from source.
- The GTK app calls `g_settings_new("org.nostr.Grotto")` at startup (`main_app.c:588`), which aborts if the schema is not found.
- launchd agent `apps/grotto/packaging/macos/org.nostr.Grotto.daemon.plist`: label `org.nostr.Grotto.daemon` (`:17-18`); program `/Applications/Grotto.app/Contents/MacOS/grotto-daemon` (`:22-29`); `RunAtLoad` (`:31-33`); `KeepAlive` with `SuccessfulExit=false` **and `NetworkState=true`** (`:35-45`); `ThrottleInterval` 10 (`:47-49`); `WorkingDirectory /tmp` (`:51-53`); environment `XDG_CONFIG_HOME` / `XDG_DATA_HOME` set to the literal string `~/Library/Application Support` (`:55-63`), which launchd does not expand, plus `GSETTINGS_SCHEMA_DIR` (`:66-67`). No `DBUS_*`, no `NOSTR_SIGNER_ENDPOINT`. A `Sockets` stanza (`/tmp/grotto.sock`) and a `MachServices` stanza (`org.nostr.Grotto`, commented "Mach service for DBus-like IPC (macOS native) — uncomment if using XPC instead of Unix sockets") are present but commented out (`:93-115`).
- Entitlements: no sandbox, no app group; keychain groups `$(AppIdentifierPrefix)org.nostr.Grotto` and `$(AppIdentifierPrefix)org.gnostr.shared`; network client and server; temporary mach-lookup exceptions for `org.nostr.Grotto` and `org.nostr.Signer` (`packaging/macos/entitlements.plist:32-68`, `entitlements-release.plist:21-46`).
- The bundle ships no D-Bus daemon. `packaging/macos/README.md:247-259` still documents `launchctl load` / `unload`, and `:74` a `GNOSTR_SIGNER_VERSION` build variable.
- Keys: Keychain is compiled in when `__APPLE__` and not `GROTTO_NO_KEYCHAIN` (`apps/grotto/src/secret_store.c:33-45`), service `"Gnostr Identity Key"`, non-synchronizable (`:464`).

**Nobody verified the packaged macOS app end to end during planning.** With no bundled bus, `main_daemon.c:137`, the launcher not being the bundle executable, and `signer_caller_is_manager()` closed off Linux, the working baseline on macOS is unknown and is the first thing to establish (WI-0).

### 3.8 Keyfob's contracts

Wire types:

- `NostrEvent` — `kind:Int`, `pubkey:String` (required by the `Codable` type), `created_at:Int`, `tags:[[String]]`, `content:String`, optional `id`, `sig` (`Keyfob/Sources/KeyfobCore/Event.swift:3-10`).
- `SignatureResponse` — `{ id, sig, pubkey }` (`Keyfob/Sources/KeyfobCrypto/Signer.swift:5-9`).

| Contract | Definition | macOS status in Keyfob |
|---|---|---|
| XPC `KeyfobXPCProtocol` | `sign(eventJSON:clientBundleID:originHint:with:)` → `(Data?, NSError?)`; `getPublicKey(clientBundleID:with:)` → `(String?, NSError?)` (`Keyfob/Sources/KeyfobBridge/KeyfobXPCProtocol.swift:3-8`). Errors: domain `KeyfobXPC`, `404` no active identity, `403` caller not allowed (`Keyfob/Apps/KeyfobXPC/KeyfobXPCService.swift:8-25`, `:37-52`). | Hosted with `NSXPCListener.service()` (`KeyfobXPCService.swift:71`) as an `xpc-service` target (`Keyfob/Build/xcodegen/project.yml:85-86`, `:150-159`), so it is private to the Keyfob app bundle. Nothing in the repo uses a Mach service name, `SMAppService`, an audit token, or a code-signing requirement. Caller identity is the caller-supplied `clientBundleID`. Service name is `$(KEYFOB_BUNDLE_ID_BASE).mac.xpc` with base `com.example.keyfob` (`Keyfob/Build/Keyfob.xcconfig:17-22`, `:41`). In-bundle clients: `Keyfob/Apps/Keyfob-macOS/XPCClient.swift:18-52` and the Safari App Extension. |
| Universal Link | `https://<KEYFOB_UL_HOST>/app/sign?payload=<b64url event>&cb=<callback>&origin=<origin>` and `/app/pubkey?cb&origin`; reply is the callback URL with `ok=1&id&sig&pubkey` or `ok=0&code&msg` (`Keyfob/Sources/KeyfobBridge/URLRouter.swift:50-106`; `BridgeHandler.swift:6-44`). 16 KB payload cap (`URLRouter.swift:8`). Codes emitted: `invalid`, `no_identity`. | Wired in the macOS app delegate (`Keyfob/Apps/Keyfob-macOS/AppDelegate.swift:36-43`); host is the placeholder `keyfob.example.com` (`URLRouter.swift:10-15`). |
| Custom URL scheme | `keyfob://sign?payload&cb&origin` (`URLRouter.swift:7`, `:29-48`). | Not registered on macOS: `Keyfob/Apps/Keyfob-macOS/Info.plist` has no `CFBundleURLTypes`, and the macOS delegate has no open-URL handler. |
| App Intent | `SignNostrEvent`, `eventJSON: String` → JSON string `{id,sig,pubkey}` (`Keyfob/Sources/KeyfobBridge/SignIntent.swift:7-27`). | Compiled for macOS 13+; Swift-only. |
| Safari App Extension | page messages `keyfob_getPublicKey` / `keyfob_signEvent` bridged to XPC (`Keyfob/Extensions/KeyfobSafariAE/SafariExtensionHandler.swift:16-90`). | In-bundle XPC client. |

Behaviour behind the entry points: `IdentityGate.requireActiveIdentity()`, then the legacy `SignOrchestrator.prepareAndSign(event:origin:mode:)`, whose own comment says it "does not use `IdentityStore` or the full pipeline" (`Keyfob/Sources/KeyfobCore/Orchestrator.swift:199-206`). `Signer.tagsToSDK` pads short tags and drops empty ones (`Keyfob/Sources/KeyfobCrypto/Signer.swift:119-133`). The newer `OperationPipeline` models NIP-44 and NIP-04 as well (`Keyfob/Sources/KeyfobCore/SignerOperation.swift:17-23`; `Orchestrator.swift:134-159`), but no IPC entry point exposes anything beyond sign and get-public-key.

Documentation drift in Keyfob: `Keyfob/Docs/INTEGRATION.md:109-115` shows a single `Result`-based method and `:101` calls the event `pubkey` optional; the code has two methods with optional result/error pairs and a required `pubkey`.

**Compiler-verified Objective-C surface.** Running `swiftc -emit-objc-header` on Keyfob's protocol file yields:

```objc
SWIFT_PROTOCOL("_TtP12KeyfobBridge17KeyfobXPCProtocol_")
@protocol KeyfobXPCProtocol
- (void)signWithEventJSON:(NSData * _Nonnull)eventJSON clientBundleID:(NSString * _Nonnull)clientBundleID originHint:(NSString * _Nullable)originHint with:(void (^ _Nonnull)(NSData * _Nullable, NSError * _Nullable))reply;
- (void)getPublicKeyWithClientBundleID:(NSString * _Nonnull)clientBundleID with:(void (^ _Nonnull)(NSString * _Nullable, NSError * _Nullable))reply;
@end
```

The selectors are `signWithEventJSON:clientBundleID:originHint:with:` and `getPublicKeyWithClientBundleID:with:`. The Objective-C runtime name of the Swift protocol is module-mangled, so a hand-written `@protocol KeyfobXPCProtocol` in Grotto has a different runtime name. NSXPC is expected to match on selector and argument classes rather than protocol name; that expectation is unverified and is proven or refuted by the interoperability spike in WI-0.

### 3.9 Contract gap between the two signers

| Concern | Keyfob contract | Grotto today | Adaptation |
|---|---|---|---|
| Sign result | `{id, sig, pubkey}` | full signed event JSON | reduce to the triple after verifying it (§4.3) |
| Public key | 64-char hex | `npub` | NIP-19 decode to lowercase hex |
| Identity | active identity only | `identity` selector per call | empty selector = daemon default, pinned per request |
| Caller identity | caller-supplied bundle id | transport-attested principal | principal from the XPC peer; labels are display-only |
| Operations | sign, get public key | plus NIP-04, NIP-44, zap decrypt, permissions | only the two Keyfob methods are exposed over XPC |
| Errors | `KeyfobXPC` 403 / 404 | thirteen typed names | mapped in §4.4 |
| Reachability | bundle-private XPC service | launchd agent, Mach stanza commented out | launchd Mach service |

### 3.10 Platform facts established during planning

| Fact | Evidence |
|---|---|
| `NSXPCConnection` publicly exposes `auditSessionIdentifier`, `processIdentifier`, `effectiveUserIdentifier`. It has **no public audit-token property**. | SDK `Foundation.framework/Headers/NSXPCConnection.h:135-139`; `auditToken` does not appear in the header. |
| `-[NSXPCConnection setCodeSigningRequirement:]` and `-[NSXPCListener setConnectionCodeSigningRequirement:]` require macOS 13.0; they accept or reject, they do not report identity. | SDK `NSXPCConnection.h:155`, `:214`. Grotto's deployment target is 11.0. |
| `initWithMachServiceName:` exists for both listener and connection. | SDK `NSXPCConnection.h:71`, `:179`. |
| `SecCodeCreateWithXPCMessage` takes a libxpc `xpc_object_t`, so it is not reachable from NSXPC. `SecCodeCopyGuestWithAttributes` accepts `kSecGuestAttributePid` or `kSecGuestAttributeAudit`. | SDK `Security.framework/Headers/SecCode.h:126-127`, `:189-190`, `:210-211`. |
| Unix-domain sockets expose `LOCAL_PEERPID` and `LOCAL_PEERTOKEN` (peer audit token) as public socket options. | SDK `usr/include/sys/un.h:89-93`. |
| `dbus-daemon` 1.16 obtains a peer PID only via `SO_PEERCRED`, `LOCAL_PEEREID`, `cmsgcred`, or `getpeerucred`; on macOS it falls through to `getpeereid`, which yields uid and gid only. There is no `LOCAL_PEERPID` branch. | Upstream `dbus/dbus-sysdeps-unix.c:2248-2550` on the `dbus-1.16` branch. Matches `signer_caller.c:582-591`. |
| dbus supports launchd socket activation on macOS. | Homebrew dbus 1.16.2 ships `org.freedesktop.dbus-session.plist` (launchd `Sockets` entry `unix_domain_listener` with `SecureSocketWithKey`) and `share/dbus-1/session.conf:15` (`<listen>launchd:env=DBUS_LAUNCHD_SESSION_BUS_SOCKET</listen>`). |
| GLib itself does obtain a peer PID on macOS: `g_socket_get_credentials` reads `LOCAL_PEERCRED` then `LOCAL_PEERPID`, and `g_credentials_get_unix_pid` returns it. | Upstream `gio/gsocket.c:6357-6385`, `gio/gcredentials.c:684-685`; Homebrew GLib is 2.90.1. |

### 3.11 Tests, CI, and repository rules

- Grotto's IPC and approval suites need a private D-Bus session and often a display (`apps/grotto/tests/TestInventory.cmake:24-65`): `signer/dbus`, `signer/approval-controller`, `signer/approval-integration`, `signer/permission-repeat`, `signer/session-lock`, and others. `cmake/NostrcTestBus.cmake` provides the private bus and needs `dbus-daemon`. `apps/grotto/tests/test-ipc-tcp-lifetime.c` stubs `gnostr_uds_sockd_start`.
- NIP-55L: `nip55l_approval_service`, `nip55l_dbus_contract`, `nip55l_dbus_contract_fail_teardown`, `nip55l_cache_concurrency`, `nip55l_selector_safety` (`nips/nip55l/CMakeLists.txt:322-455`). NIP-5F: `test_nip5f_loopback`, `test_nip5f_negative_env`, `test_nip5f_tcp` (`nips/nip5f/CMakeLists.txt:70-89`).
- CI: the `grotto-ci.yml` matrix is Ubuntu only (`.github/workflows/grotto-ci.yml:35-40`). macOS runners exist only for the `core.macos.asan` / `libgo.macos.asan` lanes (`.github/workflows/dependency-worker.yml:18`) and fipsd.
- Repository rules that bind this work (`AGENTS.md`): local and PR checks use affected selection through `scripts/test-gate.sh` (`:79-82`); missing capabilities must fail visibly, never skip silently (`:101-103`); tests must never change the developer's default keychain or search list and must create throwaway keychains by reference with `tests/common/nostrc-test-keychain-guard.h` (`:145-153`); macOS smoke builds use `-DNIP55L_SECRET_BACKEND=libsecret` with a throwaway Secret Service on a private bus (`:154-156`); implementation work is complete when code lands, and installed-system acceptance is a separate bead with a named owner (`:16-20`).
- Keyfob: `Keyfob/Tests/KeyfobBridgeTests/BridgeTests.swift:69-98` covers universal-link rejection and callbacks; there is no XPC test.

### 3.12 Prior art

No prior plan, commit, or beads issue connects Grotto or any nostrc app to Keyfob. `bd search keyfob` is empty in both repositories; nostrc `bd search ipc` returns only `nostrc-zcll.2`, an unrelated credential-bound broker IPC feature. `Keyfob/Docs/ROADMAP.md` treats its IPC surfaces as done. nostrc's only carried-patch mechanism, `cmake/NostrdbPatches.cmake` with `third_party/patches/nostrdb`, patches build-directory copies of a submodule that is already vendored; there is no dbus source or dbus build in the repository.

## 4. Design

### 4.1 Resolved decisions

| # | Decision | Choice | Most plausible alternative, and why not |
|---|---|---|---|
| 1 | Protocol | Serve Keyfob's protocol as-is: same selectors, Foundation argument classes, and reply shapes. | A Grotto-named superset with NIP-04/NIP-44 would force every client onto a second interface and is not what was asked. It can be added later as a separate exported interface without disturbing this one. |
| 2 | Hosting | ARC Objective-C `NSXPCListener(machServiceName:)` inside `grotto-daemon`; Mach service `org.nostr.Grotto`. | The C `xpc_connection_create_mach_service` API would require re-implementing NSXPC's invocation encoding to stay compatible with Swift clients. A separate helper process adds a second custody and authorization boundary. |
| 3 | Principal | XPC peer uid and pid, bound to the process that connected → the existing `exe:<path>` principal. Code-signing identity is used only to verify privileged roles, never as the stored principal. | Bundle-id or Team-ID principals would fragment grants already stored under `exe:` and would either trust a label the client controls (bundle id) or exclude unsigned local tools (Team ID). |
| 4 | Dispatch | Explicit GLib sources attached to the gate owner's context; one serial dispatch queue for native lifecycle and reply work; nothing ever targets the main dispatch queue. | Blocking inside the XPC handler until the gate answers ties up NSXPC's queue for up to 300 s per prompt; `g_main_context_invoke` can run inline off the owner thread; the daemon's `GMainLoop` never drains the main dispatch queue. |
| 5 | Approval path | A private, launchd-activated control bus using a stock `dbus-daemon`, with the approver proven by a socket attestation handshake. | §4.6 covers the three alternatives: a patched bus that reports PIDs, peer-to-peer GDBus, and a native Control1 replacement. |
| 6 | Daemon activation | launchd is the only starter, with both `RunAtLoad` and `MachServices`. | Letting the control bus also auto-start the daemon creates two starters for one singleton; dropping `RunAtLoad` takes the bunker offline until a local client appears. |
| 7 | Secondary surfaces | None. No `keyfob:` scheme, no signing on `nostr:` / `bunker:`, no Universal Links, App Intents, or Safari extension. | Launch Services gives neither an authenticated requesting principal nor a safe callback owner (§4.8). |
| 8 | Client artifact | A standalone Objective-C protocol header, a Swift usage document, and a Swift interoperability test client. | Linking Keyfob's Swift packages would pull its app and crypto dependencies into every client. |
| 9 | Verification | A real macOS build-and-XPC CI lane plus the existing Linux regressions; until the lane exists, the same tests run locally on a Mac and are reported as local evidence. | Linux mocks cannot prove NSXPC selector matching, launchd reachability, or peer-credential behaviour. |

No Swift production target is added to Grotto.

### 4.2 Wire contract

**Protocol header.** New `apps/grotto/daemon/macos/KeyfobXPCProtocol.h` containing only Foundation imports and the protocol, transcribed from the compiler-generated declaration in §3.8 — never from the Swift source by eye. It is installed as a developer artifact and has no dependency on a Keyfob checkout. A test fixture carries its own copy of Keyfob's original Swift declaration, compiles it independently, and calls the Grotto listener, so drift in either direction fails a test.

Reply invariants: success is a non-nil result with a nil error; failure is a nil result with a non-nil error. Never both nil, never both non-nil.

**Method semantics.**

| Method | Gate operation | `a` argument | Selector |
|---|---|---|---|
| `signWithEventJSON:clientBundleID:originHint:with:` | `SIGNER_GATE_SIGN_EVENT` | validated unsigned event JSON | empty (daemon default) |
| `getPublicKeyWithClientBundleID:with:` | `SIGNER_GATE_GET_PUBLIC_KEY` | none | empty (daemon default) |

Gate context: `transport = SIGNER_TRANSPORT_XPC` (a new enumerator appended after `SIGNER_TRANSPORT_MANAGEMENT` so existing numeric values are unchanged; update the transport-name mapping and bounds checks); `claimed_name = clientBundleID`; `reason = originHint` when supplied; no flow id, no origin assertion, no pairing state, no identity override. The daemon's `--no-approval-ui` policy stays effective through the approval service.

`clientBundleID` and `originHint` are untrusted display labels. `originHint` never creates a web-origin principal; browser-origin delegation would need a separately specified installed bridge.

### 4.3 Request validation and result conversion

**Limits, applied before JSON parsing or copying into gate state:**

- event data ≤ 1 MiB (the gate's own argument bound);
- `clientBundleID` ≤ 255 UTF-8 bytes;
- `originHint` ≤ 512 UTF-8 bytes and ≤ 160 characters;
- no embedded NUL in any string that crosses into C;
- valid UTF-8 for JSON and labels;
- at most 64 accepted XPC connections;
- at most 32 outstanding calls per connection and 256 in total.

The gate's own limits still apply on top.

**Event shape.** A JSON object with:

| Field | Rule |
|---|---|
| `kind` | required integer, not boolean, 0…65535 |
| `pubkey` | required string, non-authoritative |
| `created_at` | required integer, not boolean, 1…2^53−1 |
| `tags` | required array of arrays of strings |
| `content` | required string |
| `id`, `sig` | optional string or null, discarded |
| anything else | ignored |

Duplicate object keys are rejected. Tag arrays are preserved exactly, including empty and one-element tags. JSON is produced with serialization APIs, never by string concatenation.

Two deliberate differences from Keyfob's implementation, both documented for clients:

- A positive `created_at` is required. Grotto's backend fills a zero timestamp, and a signature-triple reply cannot tell the client which value was substituted.
- Short tags are not padded or dropped. Keyfob's `tagsToSDK` normalization is an accident of its SDK, not part of the contract; compatibility here means the XPC interface and reply shapes, with NIP-01 validation stated explicitly.

The request's `pubkey` does not select an identity. The signer replaces it; the returned `pubkey` names the key that signed. Clients must rebuild the event with the returned key and verify.

**Default-identity behaviour.** The empty selector resolves to the daemon's default identity, and the approval service replaces the selector with the resolved `npub` for the life of the request. An accepted request therefore continues with its pinned identity even if the user changes the default account meanwhile; the prompt shows that identity; keys are never switched silently. Deletion, pause, revocation, backend loss, or cancellation can still end the request. Identity semantics are not changed by this work.

**Sign result.**

1. Parse the gate's full signed event.
2. Require a 64-hex `id`, 128-hex `sig`, 64-hex `pubkey`.
3. Confirm `created_at`, `kind`, `tags`, and `content` equal the validated request.
4. Verify the event id and Schnorr signature with existing library facilities.
5. Encode exactly `{id, sig, pubkey}` in lowercase hex.

A mismatch or malformed backend output becomes `Internal`; a partial triple is never returned.

**Public-key result.** Decode the gate's `npub` with the NIP-19 routine already used at `signer_nip5f.c:231-233` and return exactly 64 lowercase hex characters. An undecodable `npub` becomes `Internal`.

All checks are linear in event size. No alternate signing backend is introduced.

### 4.4 Errors

Domain `KeyfobXPC`. Keyfob's existing 403 and 404 meanings are kept; the rest are additions.

| Gate or adapter condition | Code |
|---|---:|
| `InvalidInput`, `InvalidConfig` | 400 |
| `PermissionDenied`, `ApprovalDenied` | 403 |
| `NoKeyConfigured` | 404 |
| `ApprovalTimedOut` | 408 |
| `IdentityChanged` | 409 |
| `Paused` | 423 |
| `RateLimited`, adapter capacity exceeded | 429 |
| `Cancelled` (including "signer stopped"), connection interrupted | 499 |
| `Internal`, unexpected `NotFound`, output validation failure | 500 |
| `NoApprovalAgent` | 503 |

`userInfo` carries `NSLocalizedDescriptionKey` (bounded, sanitized) and `GrottoSignerErrorName` (the canonical `org.nostr.Signer.Error.*` name when there is one). It never carries event bodies, origin hints, tokens, keys, or raw backend diagnostics.

Transport failures stay native NSXPC errors seen by the client's error handler. A client that has disconnected cannot be promised delivery of a cancellation error.

### 4.5 Caller identity for XPC peers

**Baseline, public API only.**

1. On connection acceptance, read `effectiveUserIdentifier` and `processIdentifier`. Reject the connection if the uid differs from the daemon's or the credentials cannot be read.
2. Record the peer's process start time at acceptance.
3. On every invocation, resolve the caller with a start-time-bound variant of `signer_caller_for_peer` — a new `signer_caller_for_peer_bound()` (or an `expected_start` argument) that requires `proc_start_time(pid)` to equal the recorded value. A mismatch makes the caller unidentified.

Step 3 matters because `signer_caller_for_peer` only compares start times around its own reads (`signer_caller.c:633-655`). Without the recorded value, a message queued before the peer exits could be attributed to whichever process next receives that PID.

This gives an XPC caller exactly the `exe:<path>` principal a NIP-5F socket peer of the same executable gets, so grants are shared across XPC and NIP-5F.

Rules:

- The principal never comes from `clientBundleID`; `unattested` is never set; no `claimed:` principal is ever produced for XPC.
- If resolution fails (process gone, start time changed, path unusable as an ACL key) the caller is unidentified: it may be prompted, but nothing is remembered — the existing rule at `signer_caller.h:23-25`.
- Resolution happens per invocation, so an `exec` after connecting is noticed.
- An unsigned same-user client may request signing under its executable principal. Code signing is not an allowlist for ordinary requests.
- XPC clients never gain approver or manager authority; the XPC surface exposes only the two request methods.
- No Apple types are exposed to non-Apple translation units.

**Residual risk and the private-API option.** NSXPC offers no public audit token (§3.10), so a narrow PID-reuse window remains between connection acceptance and the first start-time read. The only way to close it is the undeclared `auditToken` property on `NSXPCConnection`, which would allow `SecCodeCopyGuestWithAttributes(kSecGuestAttributeAudit)`. This plan specifies the public baseline and leaves the private-API hardening as Open Question 3; if adopted it must be feature-detected at runtime and fall back to the baseline.

### 4.6 Approval and control on macOS

#### The control bus

A private, bundle-owned D-Bus bus keeps `signer_export`, `GrottoControl`, the approval controller, `StartServiceByName` activation, name ownership, unique sender names, and every existing GUI bus call working unchanged.

- **Binary:** the stock `dbus-daemon`, copied into the bundle the same way `bundle-gtk.sh` copies other Homebrew artifacts, with its own configuration file. The runtime never uses a bus installed elsewhere on the machine.
- **Authentication:** `EXTERNAL` only; no anonymous and no TCP listener.
- **Launch:** its own launch agent with launchd socket activation, so the socket exists before any client connects. The bus adopts launchd's descriptor and must not unlink or rebind it. Upstream's pattern (§3.10) is the reference.
- **Address:** the daemon and the GTK app set `DBUS_SESSION_BUS_ADDRESS` inside their own process before any GIO or `GApplication` bus access. In the app that means at the top of `main()` (`apps/grotto/src/main_app.c:809`), ahead of `adw_application_new` (`:849`). The user's global session-bus environment is not changed.
- **Activation files:** the bus's service directory contains **only** `org.nostr.Grotto` (the GTK app). `org.nostr.Signer` is deliberately absent — see "One starter for the daemon" in §4.7.
- **GUI activation command:** `…/Contents/MacOS/grotto-launcher --gapplication-service`. The launcher sets the GTK, GSettings, and GIO paths the app needs and then `exec`s the Mach-O (`bundle-gtk.sh:426-475`), so the process the daemon sees is the real executable and request-scoped activation is preserved.

**Socket placement is a fork decided in WI-0, with different consequences:**

| | Fixed path | `SecureSocketWithKey` |
|---|---|---|
| Location | `~/Library/Application Support/Grotto/runtime/`, rendered to an absolute path by the installer | a random path chosen by launchd |
| Directory rules | owner uid, mode 0700; refuse a symlinked or wrongly owned directory; socket owner-only | replaced by launchd's own guarantees |
| Address discovery | computed by `grotto_macos_runtime` | read from a Grotto-specific variable that launchd publishes into the user's launchd environment |
| Global environment | untouched | one Grotto-specific variable is added; `DBUS_*` variables are still untouched |

The fixed path is preferred if dbus's launchd transport accepts it.

**Secret-backend interaction.** In a Keychain build the runtime always uses the control bus. In a libsecret build — which the repository requires for macOS smoke and test runs — the throwaway Secret Service runs on the control bus, or the runtime helper honours a single build-time-gated test address. There is no production environment override.

#### Proving who the approver is

On Apple, when the bus reports no PID, `identify()` must leave the caller unidentified instead of setting `unattested` (`signer_caller.c:582-591`). That removes `claimed:` principals and uid-only approvers on macOS. Other non-Linux platforms keep their current behaviour. The GTK app then needs another way to prove itself.

**Recommended: attestation handshake over a daemon-owned socket (stock bus).**

1. The daemon listens on an owner-only Unix socket in its runtime directory.
2. A client connects. The daemon reads the peer's uid, `LOCAL_PEERPID`, and `LOCAL_PEERTOKEN`, resolves the caller as it does for NIP-5F, and for approver candidates validates the running code by audit token with `SecCodeCopyGuestWithAttributes(kSecGuestAttributeAudit)`.
3. The daemon sends a single-use random token on that socket and remembers it briefly together with the resolved caller.
4. The client presents the token in one bus call from its unique bus name. The daemon binds that unique name to the resolved caller until `NameOwnerChanged` reports the name gone.
5. `identify()` consults the binding table on macOS, so `signer_caller_is_approver()` and Control1's checks work on a bound sender exactly as they do on an attested Linux sender.

Only the socket peer ever sees the token, so no other process can claim the binding. The bus call is a one-method, Apple-only interface (`org.nostr.Grotto.Attest1`, `Claim(token)`) exported by the daemon, so the canonical `org.nostr.Signer` and `org.nostr.Grotto.Control1` XML and their contract tests are untouched. `Claim` is callable by an unidentified sender; the token is its only authority.

Properties: no carried dependency patch and no dependency source build; approver verification is bound to a real audit token using public API only; every bus-daemon feature is preserved. Cost: a small listener and binding table in `nips/nip55l`, one extra interface, and an attestation step in the GTK app's startup. Ordinary D-Bus clients on macOS that do not attest stay unidentified — prompted each time, nothing remembered. Native clients are expected to use XPC; the browser native host on macOS would need to attest before it can assert origins, which is a follow-up, not part of this work (Open Question 2).

**Trusted GUI requirements** (they apply whichever route proves identity):

- `NIP55L_APPROVAL_UI_PATHS` for the macOS bundle names the installed GUI Mach-O (`…/Grotto.app/Contents/MacOS/grotto`), not the launcher script.
- An approver must be the same uid, match the existing path plus device/inode check, and run validly signed code whose signing identifier and Team ID match the daemon's own release identity.
- Development builds accept an ad-hoc-signed GUI only when the running code satisfies the installed bundle's own designated requirement.
- No production environment-variable bypass; `NIP55L_TEST_TRUST_ENV` remains test-only.
- `signer_caller_is_manager()` stays closed on macOS. The GUI uses approver authority; no new manager role is introduced. Any Control1 method that turns out to need manager authority on macOS is recorded as a finding in WI-0, not silently opened.

**Fallback A — a patched bus that reports peer credentials.** If the handshake proves unworkable, the bundled bus must report credentials itself. The patch must:

1. read `getpeereid()`, `LOCAL_PEERPID`, and `LOCAL_PEERTOKEN` when a connection is accepted;
2. store them on the authenticated connection;
3. return the PID through both `GetConnectionCredentials` and `GetConnectionUnixProcessID`, and the audit token through `GetConnectionCredentials` under a vendor-prefixed key;
4. never accept a PID or token from authentication text or client messages.

This route has a cost the nostrdb precedent does not cover, and it needs its own work item: pin the dbus source (submodule, or tarball with a hash); build it with launchd support and its dependencies (expat); fix install names for `libdbus-1` and `libexpat`; sign `dbus-daemon` and its helper individually; fail at configure time when the toolchain is missing; and re-verify the patch on every dbus upgrade. In exchange, every D-Bus caller on macOS is identified without changing clients. The bundled binary must be tested with two real processes before feature work proceeds.

**Other alternatives considered.**

- *Peer-to-peer GDBus on a daemon-owned socket, no bus daemon.* GLib reports the peer PID on macOS unpatched, but this removes everything §3.6 lists — name ownership and the daemon singleton, `StartServiceByName`, `NameHasOwner`, `NameOwnerChanged` cleanup, sender-keyed caches, `GetConnectionCredentials`, the GUI's signal filters and name watches, and `GApplication` uniqueness. It is a rewrite of the service and GUI plumbing, not a refactor, and is the last resort.
- *A native (XPC) replacement for Control1 and approvals.* Rejected: it ports the entire management and approval protocol and both of its clients for no client-visible gain.

### 4.7 Native service components and lifecycle

**`GrottoMacosXpcServer`** — new Objective-C class private to `grotto-daemon` (`apps/grotto/daemon/macos/grotto_macos_xpc.{h,m}`). It owns one `NSXPCListener`, a retained reference to the daemon's `GMainContext`, one serial `dispatch_queue_t` for native lifecycle and reply work, the connection registry, and running/stopping state. No adapter, Security-framework, or NSXPC configuration may target the main dispatch queue, because the daemon's `GMainLoop` never drains it.

C lifecycle interface, all called on the daemon owner thread, failures reported as `GError`:

- `grotto_macos_xpc_start(context, error)` → opaque server;
- `grotto_macos_xpc_stop(server)` — begins asynchronous close;
- `grotto_macos_xpc_is_drained(server)` → boolean;
- `grotto_macos_xpc_free(server)` — only after drainage.

Listener initialization failure is fatal in native mode. The service lives in the per-user Mach bootstrap namespace; clients connect with `NSXPCConnection(machServiceName:options:)` and no privileged option.

**Per-connection exported object.** Each accepted connection gets its own object implementing the protocol. It owns the peer uid, pid, and start time captured at acceptance, an opaque connection key prefixed `xpc:`, a closed flag, and per-call records holding the reply blocks. It holds no keys, grants, or policy cache.

Per invocation, on NSXPC's queue:

1. validate the bounded Foundation values (§4.3);
2. resolve the `SignerCaller` (§4.5) — here, not on the owner thread, because the resolution does blocking process reads (`signer_caller.h:112`), just as the NIP-5F bridge resolves its peer on the transport side (`signer_nip5f.c:148-159`);
3. copy the immutable request inputs and create the call record;
4. attach a source to the daemon context;
5. return to NSXPC immediately.

**Dispatch.** The source runs on the owner thread, checks the connection is still open, and calls `signer_gate_submit_full()`. The reply callback runs on the owner thread, converts the result (§4.3) or error (§4.4), and hands the reply block to the native queue. Blocks and Objective-C objects are released on the native queue; gate handles on the owner thread.

**Connection invalidation and interruption.**

- NSXPC invalidation and interruption handlers run on NSXPC's queues. They only mark the connection closed and attach a source to the owner context.
- That source calls `signer_gate_connection_closed()` with the connection key.
- Because that call delivers `Cancelled` to each outstanding reply callback **inside the call** (§3.3), the adapter's reply callback will be re-entered. It must find the call record already marked closed, drop the reply block on the native queue without sending, and must not free a record the current stack is still using.

**Normal flow.**

1. The XPC handler captures the request.
2. The owner-context source submits to the gate.
3. The gate resolves the identity on its backend worker.
4. Scoped policy allows, denies, or announces a pending request.
5. The D-Bus observer starts the GTK app through the control bus if it is not already present.
6. The app attests, subscribes, and lists pending requests, recovering anything it missed.
7. The user's decision arrives through the existing approval / Control1 methods.
8. The gate executes and replies on the owner thread.
9. The adapter validates and converts the result and schedules the native reply.
10. The call record releases its block, payload, handle, and counters.

There is no adapter-side approval timer; the gate's 300 s bound applies.

**Ordering and duplicates.**

- Each call has a monotonically increasing sequence number within its connection.
- Connection closure is terminal; every queued submission re-checks it on the owner thread before entering the gate.
- The call record enforces exactly-once completion; a synchronous gate reply must not be overwritten when `submit` then returns its handle.
- No ordering is promised between calls.
- Duplicate requests get separate completions. The gate shares one prompt among identical principal + identity + operation + arguments but still executes each surviving continuation separately (`signer_gate.h:65-67`); the adapter must not treat a shared approval as a cached signature.
- Nothing is replayed automatically after interruption, timeout, or daemon restart.

**One starter for the daemon.** launchd owns the Mach port, and only the process launchd starts can check in to it. If the control bus were also allowed to auto-start `grotto-daemon` (GDBus method calls auto-start by default, and `apps/grotto/data/org.nostr.Signer.service.in` runs the daemon directly), a bus-spawned copy could win the bus name, fail to obtain the Mach port, and leave the launchd-spawned copy exiting on `NAME_TAKEN` in a restart loop. So:

- `org.nostr.Signer` has no activation file on the control bus.
- If the GTK app starts and the signer name has no owner, `grotto_macos_runtime` asks launchd to start the job (`launchctl kickstart gui/<uid>/org.nostr.Grotto.daemon`, confirmed in WI-0) and then waits on its existing name watch.

**Daemon startup in native mode (Apple default).**

1. Establish bundle paths and the control-bus address before any GIO initialization.
2. Connect and export the signer service on the control bus.
3. Configure approval policy; construct Control1 and the bunker.
4. Acquire `org.nostr.Signer`, keeping first-owner-wins.
5. Start the attestation socket and then the Mach listener, only after name ownership succeeds.
6. Start the bunker and any explicitly configured NIP-5F endpoint.
7. Report readiness only after the listener is up.

An Apple-only `--dbus-only` flag selects the legacy path for development. Linux startup is unchanged. Native mode rejects `--system`.

**Failure behaviour.**

- *Control bus unreachable at startup:* exit non-zero with a distinct `NO_CONTROL_BUS` diagnostic, never reported as `NAME_TAKEN`. Before exiting, refuse any XPC connections already queued on the Mach port so clients fail promptly instead of hanging.
- *Control bus lost mid-run:* follow the single shutdown path below, so in-flight XPC calls receive a 499 reply before their connections are invalidated; exit non-zero with `CONTROL_BUS_LOST`.
- *Respawn rate:* bounded by the existing `ThrottleInterval`. The install helper bootstraps the bus before the daemon, so a missing bus means a broken install and must be visible in the daemon's log, not masked.
- *Listener start failure:* fatal, with its own diagnostic.

**launchd agent** (`org.nostr.Grotto.daemon.plist`):

- enables `MachServices` → `org.nostr.Grotto`;
- **keeps `RunAtLoad`**, so the daemon and the NIP-46 bunker are up from login as they are today; the Mach service additionally starts it on demand if it is not running;
- leaves the commented NIP-5F `Sockets` stanza disabled;
- removes `KeepAlive.NetworkState`, since local signing must work offline;
- sets `ExitTimeOut` explicitly (launchd's default is 20 s) to bound shutdown;
- uses the absolute installed bundle path and contains no literal `~`;
- is managed with `launchctl bootstrap`, `bootout`, and `kickstart`.

An explicit, user-run install/uninstall helper renders per-user paths and bootstraps the control bus before the daemon. Opening the DMG never installs a launch agent silently. `SMAppService` is not used because it needs macOS 13.

**Shutdown.** One idempotent path replaces the two existing copies (`main_daemon.c:122-153`, `:360-369`):

1. mark shutdown and stop accepting native connections;
2. stop the attestation socket and any optional socket listeners;
3. call `signer_approval_service_shutdown()`, which finishes every request as "signer stopped" and delivers every outstanding XPC reply as 499;
4. invalidate native connections and drain the native queue;
5. wait for the backend to drain, then free Control1, the bunker, bus registrations, the native server, and loop resources.

XPC continuations are **not** cancelled separately before step 3: doing so would go through `connection_closed`, record those requests as a client disconnect rather than a signer stop, and duplicate what step 3 already does.

The backend drain is "outstanding job count reaches zero, then notify on the owner thread", using the references jobs already hold (§3.3) — not a polling query. The GLib context keeps running until then, and the owner thread never blocks waiting for a worker that needs the owner thread to finish. The drain is bounded by `ExitTimeOut`: a worker can be stuck inside the Keychain while macOS shows an access prompt, so on overrun the daemon logs `SHUTDOWN_DRAIN_TIMEOUT` and exits rather than be killed silently. Cancellation suppresses delivery but cannot undo cryptography a backend has already completed.

### 4.8 Secondary contracts and client artifacts

**Not implemented, and why.**

- No `keyfob:` scheme: two installed apps cannot reliably co-own one scheme.
- No signing over `nostr:` or `bunker:`: URL delivery does not attest which app sent the request, and a callback scheme does not authenticate which app receives the reply. Treating such requests as coming from the GUI would lend them Grotto's own authority.
- Universal Links need an owned domain and an association file; none exists (Keyfob's own host is a placeholder).
- App Intents are Swift-only; a Safari extension is a separate product.

A future `grotto:` bridge would have to be always-unidentified and never remembered, disclose the destination explicitly, validate the callback, and enter the gate through an API that preserves unidentified provenance. It is not part of this work.

**Shipped for clients.**

- the protocol header;
- `apps/grotto/docs/macos-xpc.md`: a concise Swift example, the error table, the event restrictions of §4.3, and the identity semantics;
- guidance to hold the connection until the reply arrives, handle interruption and invalidation exactly once, verify the returned signature, and never retry automatically.

An existing Keyfob-style client must change two things to talk to Grotto: the service name, and the initializer — `NSXPCConnection(machServiceName:options:)` instead of `NSXPCConnection(serviceName:)` (`Keyfob/Apps/Keyfob-macOS/XPCClient.swift:19`). Changing only `KEYFOB_XPC_SERVICE_NAME` is not enough.

### 4.9 If the intent was delegation instead

Should Grotto be meant to hand custody and signing to the Keyfob app, Keyfob would additionally need:

1. a cross-application launchd Mach service with an install lifecycle (its XPC service is bundle-private today);
2. real caller authentication in place of the trusted `clientBundleID`;
3. a daemon-safe route from the service to its consent UI;
4. explicit identity selection and pinning semantics;
5. defined cancellation, timeout, interruption, and replay behaviour;
6. a documented identity / public-key discovery contract;
7. and on the Grotto side, a client transport and error translation behind `secret_store` / the NIP-55L backend.

Grotto would still need its own gate in front of the delegation; Keyfob's consent would be a second, separate authorization boundary. None of this is required by the serving design.

## 5. File-by-file impact

| File | Change |
|---|---|
| `apps/grotto/daemon/macos/KeyfobXPCProtocol.h` — new | Contract-only header transcribed from the compiler-generated declaration; installed as a developer artifact. |
| `apps/grotto/daemon/macos/grotto_macos_xpc.h`, `.m` — new | Listener, per-connection exported objects, call records, limits, owner-context dispatch, invalidation handling, result and error conversion. |
| `apps/grotto/daemon/macos/grotto_macos_runtime.h`, `.c` — new | Absolute bundle and runtime paths; control-bus address setup; launchd kickstart of the daemon; attestation client step. Called before GIO by both the app and the daemon. |
| `nips/nip55l/src/glib/signer_caller_macos.h`, `.m` — new | Attestation socket listener, single-use tokens, sender binding table, and audit-token code verification (Security framework). Kept out of non-Apple translation units. |
| `nips/nip55l/src/glib/signer_caller.c`, `.h` | Apple fail-closed D-Bus identification; `identify()` consults the binding table; start-time-bound peer resolution (`signer_caller_for_peer_bound` or equivalent); document XPC principal provenance. |
| `nips/nip55l/src/glib/signer_gate.h` | Append `SIGNER_TRANSPORT_XPC`; update ownership notes. |
| `nips/nip55l/src/glib/signer_approval_service.c`, `.h` | XPC transport name and bounds; backend-drain notification when the outstanding job count reaches zero. |
| `nips/nip55l/src/glib/signer_service_g.c` | Keep the singleton alive until drained; split shutdown initiation from final unexport/free as needed. `signer_export()` callers are unaffected. |
| `nips/nip55l/include/nip55l_nip5f.h` | Documentation only, if the shutdown split changes the ordering wording at `:11-14`. |
| `nips/nip55l/CMakeLists.txt` | Register the Apple source with ARC and link Security/Foundation on Apple only; macOS value for `NIP55L_APPROVAL_UI_PATHS`. Inspect the actual service-target declarations before editing. |
| `apps/grotto/daemon/main_daemon.c` | Native startup order, Apple mode parsing (`--dbus-only`, reject `--system`), attestation socket and Mach listener ownership, distinct failure diagnostics, single asynchronous cleanup path. |
| `apps/grotto/daemon/grotto_control.c` | Export the Apple-only `Attest1` interface beside Control1; review shutdown subscriptions so observers detach only after terminal outcomes. No Control1 protocol change. |
| `apps/grotto/src/main_app.c` | Call runtime initialization first in `main()`; attest after connecting. Existing activation and approval controllers unchanged. |
| `apps/grotto/CMakeLists.txt` | Apple-only Objective-C sources with `-fobjc-arc` and frameworks (following `apps/gnostr/CMakeLists.txt:483-492`), runtime helper linkage, configured activation assets, client artifacts, tests. |
| `apps/grotto/packaging/macos/org.nostr.Grotto.daemon.plist` | Enable the Mach service, keep `RunAtLoad`, drop `NetworkState`, set `ExitTimeOut`, remove literal `~`. |
| `apps/grotto/packaging/macos/org.nostr.Grotto.control-bus.plist.in` — new | Control-bus launch agent with socket activation. |
| `apps/grotto/packaging/macos/control-bus.conf.in` — new | `EXTERNAL`-only bus configuration; service directory containing only the GUI activation file. |
| `apps/grotto/packaging/macos/install-launch-agents.sh` — new | Explicit install/uninstall; absolute path rendering; directory validation; bootstrap order (bus, then daemon). |
| `apps/grotto/packaging/macos/bundle-gtk.sh`, `create-dmg.sh` | Bundle the bus binary, its configuration, the GUI activation file, and the helper; sign each executable individually before signing the bundle. |
| `apps/grotto/packaging/macos/entitlements.plist`, `entitlements-release.plist` | Remove the misleading POSIX-socket and Mach comments so they describe the IPC actually used. No sandbox or app-group change. |
| `apps/grotto/packaging/macos/README.md`, `apps/grotto/DAEMON_DEPLOYMENT.md` | Replace the obsolete `launchctl load/unload` and `GNOSTR_SIGNER_VERSION` instructions; document the control bus, install helper, native clients, failure diagnostics, rollback, and trust limits, including that `pause-on-screen-lock` has no effect on macOS. |
| `apps/grotto/docs/macos-xpc.md` — new | Client contract and Swift example. |
| `apps/grotto/tests/test-macos-xpc.m` — new | Adapter, lifecycle, limits, and conversion tests. |
| `apps/grotto/tests/macos/KeyfobInteropClient.swift` — new | Independent Swift protocol fixture making real NSXPC calls. |
| `apps/grotto/tests/test-macos-control-runtime.*` — new | Control-bus activation, attestation, trusted and untrusted approver tests. |
| `apps/grotto/tests/CMakeLists.txt`, `apps/grotto/tests/TestInventory.cmake` | Register the native tests with their required capabilities. |
| `nips/nip55l/tests/test_signer_approval_service.c` | XPC transport and shutdown-drain regressions. |
| `.github/workflows/grotto-ci.yml` | macOS build and integration lane; Linux matrix unchanged. |

Unchanged: `apps/grotto/daemon/ipc.h`, `uds_sockd.c`, the NIP-5F wire protocol and library, `org.nostr.Signer.xml`, `org.nostr.Grotto.Control1.xml`, key schemas, and Grotto's URL registrations.

Only under Fallback A: a pinned dbus source, its build integration, and the credentials patch (§4.6).

Keyfob repository: no production change. Optional documentation-only correction to `Keyfob/Docs/INTEGRATION.md` covering the real protocol declaration, the required `pubkey`, the bundle-private hosting, and the fact that `clientBundleID` is not authenticated.

Files this plan names whose internals were not read in full during planning and must be inspected before editing: `apps/grotto/daemon/grotto_control.c`; the GUI bus call sites listed in §3.6; `bundle-gtk.sh`; `create-dmg.sh`; the service-target declarations in `nips/nip55l/CMakeLists.txt`.

## 6. Risks and migration

- **The control bus and the attestation handshake are a release gate.** Launchd socket adoption by the bundled bus and audit-token code validation over a socket must be demonstrated with the bundled binaries, not assumed. If the handshake fails, Fallback A adds a dependency build; if the bus itself fails, the peer-to-peer rewrite is the only route left. Either changes WI-1 and WI-4.
- **NSXPC name matching is unproven.** If NSXPC matches on the mangled protocol name, the header must declare the protocol under that runtime name. WI-0 settles this before any adapter code is written.
- **macOS trust tightens on purpose.** Uid-only D-Bus callers can no longer approve or hold remembered `claimed:` access. Existing `claimed:` grants stay on disk and are simply never matched. D-Bus clients that do not attest are prompted every time.
- **No schema migration.** Existing `exe:` grants and scoped permissions keep working; no bundle-id grants are synthesized.
- **Same-user malware is outside the boundary.** Path principals are not durable developer identities, and XPC principals keep a narrow PID-reuse residual. Code verification protects GUI admission; it does not make user-writable policy files tamper-proof.
- **`pause-on-screen-lock` does nothing on macOS.** `org.gnome.ScreenSaver` never appears on the control bus. Feeding the setting from macOS lock notifications is a follow-up, not part of this work.
- **Upgrades need an agent reload.** The install helper boots out old jobs before switching paths and bootstraps the new ones. Two daemon generations never run together.
- **Rollback.** Stop the agents before restoring an older bundle. Keep custody and permission files; never restore unsafe broad legacy grants. Older binaries simply lack the native endpoint.
- **Sandboxed clients.** Mach lookup depends on the client's own sandbox configuration. Success with an unsandboxed client says nothing about Mac App Store clients.

## 7. Execution index

Sizes: S ≈ up to a day, M ≈ a few days, L ≈ a week or more. Each item is one bead; WI-8 is a separate owner-run acceptance bead per `AGENTS.md:16-20`.

### WI-0 — Baseline and platform prerequisites

- **Goal:** Remove the unknowns before feature code.
- **Done when** a short findings note records:
  - (a) what the current macOS build does against a session bus — including how the app gets its GTK environment when launched without the launcher, which Signer methods the GTK app calls as an ordinary client, and any Control1 call that needs manager authority;
  - (b) a throwaway Objective-C listener answering both selectors from a Swift client compiled against Keyfob's own protocol, settling the protocol-name question;
  - (c) the bundled stock `dbus-daemon` adopting a launchd socket with a private configuration, and the socket-placement fork of §4.6 decided;
  - (d) a two-process test in which the daemon side validates a peer's code signature from `LOCAL_PEERTOKEN`, for both an ad-hoc and a Developer ID signature;
  - (e) `launchctl kickstart` starting the job from the GTK app's context, and the startup-failure behaviour of §4.7 confirmed against launchd.
- **Decision gate:** if (d) fails, switch to Fallback A and add its dependency work item; if (c) fails, stop and re-plan around peer-to-peer.
- **Key files:** `apps/grotto/BUILDING.md`, `apps/grotto/daemon/grotto_control.c`, the GUI call sites in §3.6, `apps/grotto/packaging/macos/bundle-gtk.sh`, `Keyfob/Sources/KeyfobBridge/KeyfobXPCProtocol.swift`.
- **Dependencies:** none.
- **Size:** M.

### WI-1 — macOS caller identity and attestation

- **Goal:** Fail-closed D-Bus identification on Apple, start-time-bound peer resolution, and the attestation handshake with a code-verified approver.
- **Done when:** on macOS a bus caller with no PID and no binding is unidentified, never `unattested`; a bound sender is identified until its name leaves the bus; the tests in §8.3 "Identity" pass.
- **Key files:** `nips/nip55l/src/glib/signer_caller.{c,h}`, new `signer_caller_macos.{h,m}`, `nips/nip55l/CMakeLists.txt`, `apps/grotto/daemon/grotto_control.c`.
- **Dependencies:** WI-0 (c), (d).
- **Size:** L.

### WI-2 — Gate transport metadata and drain support

- **Goal:** `SIGNER_TRANSPORT_XPC` and the shutdown drain notification.
- **Done when:** existing enumerator values are unchanged; `nip55l_approval_service` covers synchronous failures, cancellation, pause and revoke during execution, and shutdown with queued and completed workers; Linux suites are green.
- **Key files:** `signer_gate.h`, `signer_approval_service.{c,h}`, `signer_service_g.c`, `nips/nip55l/tests/test_signer_approval_service.c`.
- **Dependencies:** none (can run alongside WI-0 and WI-1).
- **Size:** M.

### WI-3 — XPC adapter

- **Goal:** The protocol header and adapter, exercised against an existing test bus.
- **Done when:** the tests in §8.3 "Adapter" pass, including a Swift client using Keyfob's declaration completing both methods.
- **Key files:** `apps/grotto/daemon/macos/*`, `apps/grotto/CMakeLists.txt`, `apps/grotto/tests/test-macos-xpc.m`, `apps/grotto/tests/macos/KeyfobInteropClient.swift`.
- **Dependencies:** WI-0 (b), WI-1 (bound peer resolution), WI-2.
- **Size:** L.

### WI-4 — Control runtime, daemon startup, and packaging

- **Goal:** The control bus, GUI early initialization and attestation, native startup order, failure diagnostics, launch agents, and bundle contents, landed together so native readiness never precedes a working gate and control plane.
- **Done when:** with no ambient session bus, the daemon starts at login and on a cold Mach lookup, reaches the control bus, and summons a GUI that renders and reads its settings; `--dbus-only` still works; Linux startup behaviour is unchanged.
- **Key files:** `apps/grotto/daemon/main_daemon.c`, `apps/grotto/src/main_app.c`, `apps/grotto/daemon/macos/grotto_macos_runtime.{h,c}`, `apps/grotto/packaging/macos/*`.
- **Dependencies:** WI-0 (c), (e); WI-1; WI-3.
- **Size:** L.

### WI-5 — End-to-end approval and lifecycle races

- **Goal:** Prove the approval path and race behaviour on the assembled system.
- **Done when:** the tests in §8.3 "Control runtime and races" pass using synchronization hooks and bounded event waits, with no sleeps.
- **Key files:** `apps/grotto/tests/test-macos-control-runtime.*`, `apps/grotto/tests/TestInventory.cmake`.
- **Dependencies:** WI-4.
- **Size:** M.

### WI-6 — Client artifacts and documentation

- **Goal:** Header installation, `macos-xpc.md`, updated deployment and packaging docs; optional Keyfob doc correction.
- **Done when:** the documents match shipped behaviour and the Swift example compiles as part of the interop fixture.
- **Key files:** `apps/grotto/docs/macos-xpc.md`, `apps/grotto/DAEMON_DEPLOYMENT.md`, `apps/grotto/packaging/macos/README.md`, `Keyfob/Docs/INTEGRATION.md`.
- **Dependencies:** WI-3, WI-4.
- **Size:** S.

### WI-7 — macOS CI lane

- **Goal:** A macOS job in `grotto-ci.yml` that builds Grotto and runs the native tests.
- **Done when:** the lane runs the XPC and control-runtime tests with isolated `HOME` / XDG paths, test-only credentials, and the libsecret test topology of §4.6; proves the default keychain and search list are untouched; and fails visibly when a required capability is missing.
- **Key files:** `.github/workflows/grotto-ci.yml`, `apps/grotto/tests/TestInventory.cmake`.
- **Dependencies:** WI-5.
- **Size:** M.

### WI-8 — Installed acceptance (separate bead, owner: the maintainer)

- **Goal:** Acceptance on a signed, installed bundle.
- **Done when:** the checklist in §8.4 is completed and recorded.
- **Dependencies:** WI-4, WI-6.
- **Size:** S.

Order: WI-0 → (WI-1 ∥ WI-2) → WI-3 → WI-4 → WI-5 → (WI-6 ∥ WI-7) → WI-8.

## 8. Verification

### 8.1 Commands

- Configure and build: `cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release`, then `cmake --build build --target grotto grotto-daemon` (`apps/grotto/BUILDING.md:82-85`). macOS smoke builds add `-DNIP55L_SECRET_BACKEND=libsecret` (`AGENTS.md:154-156`).
- Bundle: configure with `-DBUILD_MACOS_BUNDLE=ON`, build the `macos-bundle` target.
- Affected tests: `scripts/test-gate.sh`; plan only with `scripts/test-gate.sh --base "$BASE" --head "$HEAD_SHA" --explain`.
- Keychain safety: `scripts/check-macos-keychain.sh` before and after any local macOS run.
- Agents: `launchctl bootstrap gui/$(id -u) <plist>`, `launchctl kickstart -k gui/$(id -u)/org.nostr.Grotto.daemon`, `launchctl print gui/$(id -u)/org.nostr.Grotto.daemon`, `launchctl bootout gui/$(id -u)/org.nostr.Grotto.daemon`.

### 8.2 Regression suites that must stay green

`nip55l_approval_service`, `nip55l_dbus_contract`, `nip55l_dbus_contract_fail_teardown`, `nip55l_cache_concurrency`, `nip55l_selector_safety`; `test_nip5f_loopback`, `test_nip5f_negative_env`; Grotto `signer/dbus`, `signer/approval-controller`, `signer/approval-integration`, `signer/permission-repeat`, `signer/session-lock`, `signer/bunker`, and `grotto-test-ipc-tcp-lifetime`. These run on Linux today.

### 8.3 New test cases

**Adapter** (`test-macos-xpc.m`, `KeyfobInteropClient.swift`):

- both methods succeed from a Swift client compiled against Keyfob's own protocol declaration;
- event validation: missing field, boolean in place of integer, `kind` out of range, `created_at` zero, non-string tag element, duplicate key, oversized data, invalid UTF-8, embedded NUL in a label;
- tags with zero and one element are signed unchanged;
- a request `pubkey` differing from the signer's is replaced, and the reply names the signing key;
- backend output with a wrong id, bad signature, or altered content yields 500 and no partial result;
- every gate error name maps to its code, with `GrottoSignerErrorName` set;
- connection, per-connection call, and global call limits yield 429;
- reply invariants: never both nil, never both non-nil;
- disconnect while two calls are pending: both records are released exactly once and nothing is sent.

**Identity** (`nips/nip55l` tests):

- wrong uid is rejected; an exited process is unidentified;
- a start time that differs from the one recorded at acceptance is unidentified;
- an unsigned ordinary client is accepted as a requester under its `exe:` principal;
- a bus caller with no PID and no binding is unidentified, never `unattested`;
- an attestation token is single-use, expires, and binds only the unique name that presents it;
- a process other than the socket peer cannot claim a binding;
- a GUI with a mismatched signature binds as an ordinary caller and is refused as approver;
- the binding is dropped when the name leaves the bus;
- an XPC caller and a NIP-5F caller from the same executable share one grant.

**Control runtime and races** (`test-macos-control-runtime`), run with inherited session-bus variables unset:

- daemon start at load, and cold Mach activation when it is not running;
- GUI started by bus activation with an empty environment renders and reads its settings;
- GUI summon; pending recovery after a late GUI start;
- allow once, remembered permission, deny, `--no-approval-ui` rejection, daemon PID stable across requests;
- an untrusted same-user process cannot answer an approval;
- the control bus never starts a second daemon when the GTK app calls the signer first;
- disconnect before dispatch, during identity resolution, while pending, and during backend work;
- two joined requests with one client disconnected — the other still completes;
- interruption and reconnect without replay;
- daemon shutdown with calls outstanding → each receives 499 "signer stopped", and request history records a signer stop, not a client disconnect;
- shutdown drain overrun → `SHUTDOWN_DRAIN_TIMEOUT` and exit within `ExitTimeOut`;
- control bus unavailable at startup → non-zero exit with `NO_CONTROL_BUS`, queued XPC connections refused promptly;
- control bus lost mid-run → in-flight calls receive 499, then exit with `CONTROL_BUS_LOST`;
- listener start failure → fatal with its own diagnostic;
- GUI replacement while a request is pending.

### 8.4 Installed acceptance checklist (WI-8)

A signed installed bundle; signing while offline; login and logout; the bunker reachable after login with no local client having connected; explicit agent removal; upgrade with agent reload; real Keychain behaviour with a real identity; an independently signed external client. Automated adapter tests do not substitute for these.

### 8.5 Release acceptance

A native client completes both methods through the real gate with no ambient session bus; an untrusted process cannot answer approvals; cancellation leaves no pending continuation or leaked service lifetime; no new code path reads signing keys outside the existing backend.

Until WI-7 lands, macOS results come from local runs and must be reported as local evidence, not CI proof.

## 9. Open questions

1. **Direction.** Serve (this plan) or delegate to the Keyfob app (§4.9)? Asked twice during planning without an answer. Delegation invalidates §4 and moves most of the work into Keyfob.
2. **Unidentified D-Bus clients on macOS.** Is it acceptable that ordinary same-user D-Bus clients on macOS — including the browser native host — are prompted every time unless they adopt the attestation handshake? Yes confirms the recommended route. No means Fallback A (the patched bus), with its dependency build.
3. **Private audit-token hardening for XPC.** Accept the public-API baseline, or additionally use the undeclared `NSXPCConnection.auditToken` with runtime feature detection? The second closes the remaining PID-reuse window and is common practice outside the App Store, but depends on private API.
4. **Release secret backend.** Will release builds use only the Keychain backend? If so, the libsecret interaction in §4.6 is test-only.
5. **Deployment target.** Stay at macOS 11.0, or raise to 13.0? Raising it would allow `setConnectionCodeSigningRequirement:` and `SMAppService`, but neither replaces peer identification, so this plan does not require it.
6. **Mach service name.** `org.nostr.Grotto` is already entitled and anticipated by the launchd plist, but it equals the GUI bundle id and its D-Bus name. A dedicated name such as `org.nostr.Grotto.signer` would be less ambiguous at the cost of an entitlement edit. The plan uses `org.nostr.Grotto`.
7. **Keyfob documentation.** Correct `Keyfob/Docs/INTEGRATION.md` as part of WI-6, or leave Keyfob untouched?

## 10. Changes from the generated planning baseline

The generated specification this plan was built from was checked against the code, the SDK, and an independent design critique (`docs/reviews/grotto-macos-keyfob-ipc-plan-critique-2026-11-29.md`). These points were changed, and why:

| Baseline said | Now | Reason |
|---|---|---|
| XPC principals are "audit-token-derived" using "public supported APIs only". | Public baseline is uid + pid bound to the start time recorded at acceptance; audit-token binding is an open, private-API option. | `NSXPCConnection` has no public audit token (SDK `NSXPCConnection.h:135-139`); per-call re-resolution alone does not bind to the connecting process (`signer_caller.c:633-655`). |
| Prove the approver with a private bus carrying a PID-credentials patch, "if the selected upstream dependency lacks this capability". | Recommended: stock bus plus a socket attestation handshake. The patched bus is Fallback A, with its build cost stated. | Stock dbus 1.16 does lack it (§3.10), and the repository has no dbus source or build to patch (`cmake/NostrdbPatches.cmake` only patches vendored nostrdb). `LOCAL_PEERTOKEN` gives a genuine audit token over a socket with public API. |
| Privileged D-Bus calls get "audit-token-bound code validation". | True for the handshake. For Fallback A it requires the patch to relay the audit token as well as the PID. | Stock dbus relays neither; a PID-only patch would leave validation PID-based. |
| The control bus's service directory includes signer and GUI activation files. | GUI only. launchd is the sole starter of the daemon. | A bus-spawned daemon cannot check in to launchd's Mach port, and the loser of the name race exits non-zero (`main_daemon.c:122-153`). |
| On-demand activation instead of login startup. | `RunAtLoad` kept alongside `MachServices`. | The bunker starts only once the daemon owns the name (`main_daemon.c:109-120`); on-demand alone would leave it offline until a local client connected. |
| Shutdown step: cancel native continuations before shutting down the approval service. | Removed. | `signer_approval_service_shutdown` already delivers every reply (`signer_approval_service.c:1725-1731`); cancelling first records a client disconnect instead of a signer stop. |
| Shutdown drain via an "asynchronous drain/status facility", unbounded. | Job-count-zero notification, bounded by an explicit `ExitTimeOut`. | Jobs already hold references released on the owner context (`:1287-1295`); a worker can block in the Keychain past launchd's kill timeout. |
| `connection_closed` "independently detaches one connection's continuations". | It delivers `Cancelled` synchronously on the owner thread; the invalidation path is specified around that. | `signer_approval_service.c:459-497`, `:1668-1685`. |
| A dedicated Foundation run-loop thread for native lifecycle work. | One serial dispatch queue; nothing targets the main queue. | NSXPC is queue-based and the daemon's `GMainLoop` never drains the main dispatch queue. |
| Approval alternatives: private bus vs native Control1 replacement. | Peer-to-peer GDBus added and ranked last. | GLib reports peer PIDs on macOS unpatched, but the service and GUI depend on bus-daemon semantics throughout (§3.6). |
| Selectors to be taken from a compiler-generated header (not yet generated). | Recorded verbatim, with the mangled protocol name. | Generated during planning (§3.8). |
| Bundle changes listed under `create-dmg.sh` only. | `bundle-gtk.sh` added. | It performs the library bundling and writes the launcher (`bundle-gtk.sh:178-229`, `:426-475`). |
| Approver paths set through `NIP55L_APPROVER_PATHS`. | The CMake cache variable is `NIP55L_APPROVAL_UI_PATHS`; `NIP55L_APPROVER_PATHS` is the compile definition it feeds. | `nips/nip55l/CMakeLists.txt:214-239`. |
| Installed acceptance as the last implementation stage. | Its own owner-run bead (WI-8). | `AGENTS.md:16-20`. |
| — | Added: WI-0 baseline of the current macOS build; control-bus failure behaviour; libsecret test topology; socket-placement fork; `pause-on-screen-lock` note. | Each was unspecified in the baseline and is needed to build or test the design. |

## 11. References

- nostrc: `apps/grotto/ARCHITECTURE.md`, `apps/grotto/DAEMON_DEPLOYMENT.md`, `apps/grotto/BUILDING.md`, `apps/grotto/packaging/macos/README.md`, `nips/nip55l/README.md`, `nips/nip5f/README.md`, `nips/nip5f/ADR-0001-api.md`, `docs/TESTING.md`, `AGENTS.md`.
- Design critique of this plan: `docs/reviews/grotto-macos-keyfob-ipc-plan-critique-2026-11-29.md`.
- Keyfob: `Keyfob/Docs/INTEGRATION.md`, `Keyfob/Docs/POLICY.md`, `Keyfob/Docs/SECURITY.md`, `Keyfob/Docs/ROADMAP.md`.
- Apple: [NSXPCConnection](https://developer.apple.com/documentation/foundation/nsxpcconnection), [NSXPCListener setConnectionCodeSigningRequirement](https://developer.apple.com/documentation/foundation/nsxpclistener/setconnectioncodesigningrequirement(_:)), [SMAppService.agent(plistName:)](https://developer.apple.com/documentation/servicemanagement/smappservice/agent(plistname:)).
- dbus: [`dbus/dbus-sysdeps-unix.c`, branch dbus-1.16](https://gitlab.freedesktop.org/dbus/dbus/-/blob/dbus-1.16/dbus/dbus-sysdeps-unix.c), [`README.launchd`](https://gitlab.freedesktop.org/dbus/dbus/-/blob/dbus-1.16/README.launchd).
- GLib (GitHub mirror): [`gio/gsocket.c`](https://github.com/GNOME/glib/blob/main/gio/gsocket.c), [`gio/gcredentials.c`](https://github.com/GNOME/glib/blob/main/gio/gcredentials.c).
