# Shared libpeas plugin interface for gobject-nostr apps: Plan

**Status:** `plan-only`. Specification complete; no implementation started; no checks in this plan have been run. Seven open questions (section 10) carry a stated default each; three of them (1, 5, 6) change what is frozen in a public ABI and should be answered before WI-1 and WI-8.
**Primary bead:** not yet filed (see WI-0).
**Scope:** new `nostr-plugin/` library, `apps/gnostr`, `gnome/groundhog`, and host integration for `gnome/nostr-share` and `gnome/nostr-seal`.

## 1. Goal

Define one standardized, versioned libpeas-2 plugin interface that every app built on `nostr-gobject` / `nostr-gtk` can host; replace Gnostr's app-private `Gnostr*` plugin API with it; and restructure Groundhog so that features are loaded as plugins instead of being compiled into the core application.

## 2. Binding user decisions (2026-12-18)

1. **Interface home:** no preference; this plan compares the options and recommends one (section 5.1).
2. **Gnostr:** migrate fully. The host and all 14 in-tree plugins move to the standard interface; the `Gnostr*` plugin API is removed. No long-lived compatibility API.
3. **Groundhog:** extract as much as practical. Conversation backends (NIP-29, MLS, Buzz), calls and media become plugins; core keeps shell, store, identity and relay plumbing.
4. **Distribution and trust:** third-party, user-installed plugins are supported in every app, and the interface carries a stable, versioned ABI commitment.

## 3. Summary

Create **`nostr-plugin`**, a dedicated, GTK-independent shared library that owns the libpeas-2 C ABI and the common host runtime. Apps provide services to plugins through instance-scoped adapters (host-implemented GObject interfaces) rather than by exporting symbols from their executables, so one plugin binary can load in more than one host.

Migrate Gnostr and all 14 modules in a single cutover, preserving bundled plugin IDs and data. In Groundhog, establish the host and prove the boundary with **calls**, then extract NIP-29, Buzz, MLS, attachments, voice and web media. Keep the shell, the encrypted store and its migrations, account and signer custody, relay policy, and basic NIP-17 messaging in core.

User-installed modules require explicit trust in each app. Native plugins are **not sandboxed**: capability declarations gate what the API hands out, not what the code can reach.

The shared runtime and the Gnostr cutover are targeted replacements. Groundhog needs a broader refactor at the conversation, window and account-service boundaries: merely changing its static libraries to `MODULE` would leave core directly invoking feature symbols and would duplicate process-owned types and state.

## 4. Current state

### 4.1 Gnostr's existing plugin system (the reference implementation)

- **API header:** `apps/gnostr/src/gnostr-plugin-api.h` (1,786 lines), implementation `apps/gnostr/src/gnostr-plugin-api.c` (about 2,640 lines). It lives inside the app, not in a shared library. The header calls itself stable and names libpeas 2 (`gnostr-plugin-api.h:1-5`). It carries about 80 GObject-Introspection annotations, but no GIR is generated for it.
- **Three interfaces** (`G_DECLARE_INTERFACE`):
  - `GnostrPlugin` (`:47-91`): `activate`, `deactivate`, `get_name`, `get_description`, `get_authors`, `get_version`, `get_supported_kinds`.
  - `GnostrEventHandler` (`:173-211`): `handle_event`, `can_handle_kind`. The header states handlers run on the main thread (`:193-201`).
  - `GnostrUIExtension` (`:269-431`): `create_menu_items`, `create_settings_page`, `create_note_decoration`, `get_sidebar_items`, `create_panel_widget`.
- **Host context:** opaque `GnostrPluginContext` (`:41-42`); 115 `gnostr_plugin_context_*` identifiers in the header. Categories by header line range:
  - lifecycle / host setup `:478-516` (`new`, `free`, `set_main_window`, `set_pool`): host-only
  - application / window `:531-571` (`get_application`, `get_main_window`, `get_navigation_view`): GTK-generic
  - repo browser `:583-652` (`add_repository`, `clear_repositories`, `add_patch`, `add_issue`): Gnostr-specific (NIP-34 UI)
  - relay / network / subscriptions `:663-918` (15 functions; `get_relay_urls`, `publish_event_async`, `publish_event_to_relay_ack_async`, `request_relay_events_async`, `subscribe_relays`, `query_relays_async`): headless, nostr-generic
  - storage / event subscriptions `:930-1023` (`query_events`, `get_event_by_id`, `subscribe_events`, `store_data`, `load_data`, `delete_data`): headless; assumes a nostrdb-style event store
  - settings `:1035-1047` (`get_settings`)
  - identity / navigation / signing `:1059-1154` (`get_user_pubkey`, `request_sign_event`, `open_profile_panel`, `open_thread_view`, `open_dm_conversation`): signing is generic, the navigation helpers are Gnostr-specific
  - encryption `:1170-1465` (12 NIP-44 functions including self-encrypt and bytes variants): headless, generic
  - actions `:1471-1525` (`register_action`, `unregister_action`, `dispatch_action`)
- **Versioning:** `GNOSTR_PLUGIN_API_MAJOR_VERSION` 1 / `MINOR_VERSION` 4 (`:25-26`); `gnostr_plugin_api_check_version` (`:37`) requires exact major and host minor >= required minor. No capability or permission mechanism.
- **Host / manager** (`apps/gnostr/src/util/gnostr-plugin-manager.c`, public API in `.h:28-105`):
  - Uses the process-default engine `peas_engine_get_default()` (`:181`, again `:729`).
  - `gnostr_plugin_manager_discover_plugins()` adds search roots (`:22-30`, `:224-249`): `~/.local/share/gnostr/plugins`, `/usr/share/gnostr/plugins`, `/usr/local/share/gnostr/plugins`, the build-tree `GNOSTR_DEV_PLUGIN_DIR` (`apps/gnostr/CMakeLists.txt:141-142`), and the `GNOSTR_PLUGIN_PATH` environment variable (`:243`); rescan at `:257`.
  - `load_enabled_plugins()` reads GSettings schema `org.gnostr.Client.plugins`, key `enabled-plugins` (`apps/gnostr/data/schemas/org.gnostr.gnostr.gschema.xml:341`; read `:314-320`), with a `GNOSTR_ENABLE_PLUGINS` environment fallback (`:300`), and loads modules (`:330-355`). Enable/disable write the setting (`:399-414`, `:444-461`); unload at `:429`; shutdown unload loop `:540-548`. `gnostr_plugin_manager_disable_plugin` returns `void` today (`.h:81`), so it cannot report refusal.
  - A `PeasExtensionSet` for `GNOSTR_TYPE_PLUGIN` drives extension-added/removed callbacks (`:338-344`, `:569-631`). `on_extension_added()` creates the context, retains the instance, activates it, and publishes sidebar items (`:598`). Window attachment can add sidebar items later (`:658-673`, `:691`). `on_extension_removed()` removes sidebar UI before deactivating and freeing the context.
  - **Settings pages create a second extension instance** via `peas_engine_create_extension` (`:742-757`) and retain it on the returned widget, separate from the activated instance that sidebar and panel code uses.
  - Panel widgets are requested from `apps/gnostr/src/ui/gnostr-session-view.c:1434`.
  - Plugin-management UI: `apps/gnostr/src/ui/gnostr-plugin-manager-panel.c`; Blueprints `data/ui/widgets/gnostr-plugin-manager-panel.blp` and `gnostr-plugin-row.blp` (`apps/gnostr/CMakeLists.txt:86-87`).
- **`GnostrEventHandler` is vestigial.** A tree-wide search finds `gnostr_event_handler_handle_event` and `gnostr_event_handler_can_handle_kind` only at their declaration (`gnostr-plugin-api.h:253`, `:267`) and definition (`gnostr-plugin-api.c:286`, `:299`). Nothing calls them. The eight plugins that implement the interface receive events through explicit subscriptions (`subscribe_events` has 18 call sites).
- **The 14 plugins** (`apps/gnostr/plugins/`), interfaces implemented, and source size excluding tests:

  | Plugin | Plugin | EventHandler | UIExtension | LOC |
  |---|---|---|---|---|
  | communikeys-communities | x | | x | 3,258 |
  | concord-communities | x | | x | 10,106 |
  | mls-groups | x | x | x | 10,556 |
  | nip17-dms | x | x | x | 418 |
  | nip29-groups | x | | x | 6,585 |
  | nip34-git | x | x | x | 3,323 |
  | nip47-nwc (not in the app's default dependency list, `apps/gnostr/CMakeLists.txt:425-437`) | x | x | x | 1,217 |
  | nip49-keyencrypt | x | | | 184 |
  | nip55-androidsigner | x | | | 273 |
  | nip57-zaps | x | x | x | 579 |
  | nip64-chess | x | x | x | 520 |
  | nip77-negentropy | x | | x | 504 |
  | nip98-httpauth | x | | x | 257 |
  | nip99-marketplace | x | x | x | 624 |

- **Plugins stay inside the API.** No plugin includes an app-internal header. Includes are `gnostr-plugin-api.h`, the plugin's own files, and shared libraries (`marmot-gobject-1.0`, `nostr-gobject-1.0/gn-blossom-client.h`, libnostr `nostr-event.h` / `nostr-tag.h` / `nostr-kinds.h`, NIP libraries `nip29.h`, `nip_concord.h`, `nip_communikeys.h`).
- **Context API actually used** (call-site counts across plugins): `unsubscribe_events` 32, `query_events` 22, `subscribe_events` 18, `request_sign_event` 16, `get_user_pubkey` 11, `publish_event_async` 10, `load_data` 7, `get_relay_urls` 7, `store_data` 5, `publish_event_to_relay_ack_async` 5, `request_relay_events_async` 4, `publish_event_to_relays_async` 4, the NIP-44 family 1-4 each, `get_main_window` 4, `delete_data` 3, `get_event_by_id` 3, `query_relays_async` 3, `get_navigation_view` 2, `register_action` 2, `add_patch` / `add_issue` 2 each, `open_thread_view` / `open_profile_panel` / `open_dm_conversation` / `clear_repositories` / `subscribe_relays` 1 each. **Unused by any plugin:** `dispatch_action`, `get_application`, `get_pool`, `get_settings`, `is_logged_in`, `publish_event` (sync), and the host-only `new` / `free` / `set_main_window` / `set_navigation_view` / `set_pool`.
- **Build wiring** (per-plugin `CMakeLists.txt`, for example `apps/gnostr/plugins/nip57-zaps/CMakeLists.txt`):
  - `add_library(<name> MODULE ...)`. There is no shared CMake helper and no `apps/gnostr/plugins/CMakeLists.txt`; each plugin repeats the boilerplate.
  - Each module **compiles `apps/gnostr/src/gnostr-plugin-api.c` into itself** with `GNOSTR_PLUGIN_BUILD=1`, which excludes the host-only regions (`gnostr-plugin-api.c:14-31`, `:34-172`, `:181-441`, `:449-2637`). The context functions are therefore undefined in the module and resolved from the host executable at load time; macOS uses `-undefined dynamic_lookup`.
  - **Unverified:** the ELF mechanism by which the executable provides those symbols. No `ENABLE_EXPORTS` or `-rdynamic` appears in `apps/gnostr/CMakeLists.txt`. `nostr-gobject/CMakeLists.txt:342-353` separately documents an intentional executable-owned archive contract on ELF. Neither arrangement is a suitable plugin SDK dependency. WI-0 inspects the old dynamic imports; repairing the old ELF behaviour is not a prerequisite for replacing it.
  - Visibility: `nostrc_library_visibility(<plugin> GNOSTR_PLUGIN_ENTRY "gnostr/<plugin>-export.h" "" NO_INSTALL)` (`apps/gnostr/CMakeLists.txt:392-408`; helper at `cmake/NostrcVisibility.cmake:78-92`). `nostrc_module_visibility(target SYMBOLS symbol...)` (`:94-138`) exists for fixed-ABI `dlopen` modules: it exports exactly the listed symbols and fails the build if the dynamic symbol table differs.
  - Descriptor: `[Plugin]` with `Module`, `Name`, `Description`, `Authors`, `Version`, `Copyright`, `Website`, `Builtin=true`, `Loader=c`. No `X-` keys and no ABI key.
  - Install: module and `.plugin` to `${CMAKE_INSTALL_DATADIR}/gnostr/plugins/<name>/`.
  - Conditional plugins: `nip29-groups`, `communikeys-communities`, `concord-communities` build only when their NIP library targets exist (`apps/gnostr/CMakeLists.txt:376-390`).
- **Tests:** `gnostr-plugin-load` runs the real app binary with `--test-plugin-load <dirs>` (`apps/gnostr/CMakeLists.txt:409-423`; labels `gnostr;plugin;integration`; requires a display and a private bus), and that path creates its own engine with `peas_engine_new()` (`apps/gnostr/src/main_app.c:428`). `tests/test_plugin_raw_relay_api.c` and `tests/test_plugin_publish_ack.c` link `src/gnostr-plugin-api.c` against `tests/plugin_api_app_stubs.c` (`:1032-1067`). There are 12 test sources under `plugins/*/tests`.
- **Dependency:** `pkg_check_modules(LIBPEAS REQUIRED IMPORTED_TARGET libpeas-2)` with no version floor (`apps/gnostr/CMakeLists.txt:57`), linked at `:359-361` with `HAVE_LIBPEAS=1`. Local Homebrew provides libpeas 2.2.1.

### 4.2 Groundhog today (no plugin system)

- **Shape:** C, CMake (`gnome/groundhog/CMakeLists.txt`, 4,334 lines), GTK4/libadwaita. The `groundhog` executable is built from `src/main.c` (`:219`) and linked to static `groundhog-ui` (`:207`) plus roughly 70 further `STATIC` libraries, one per slice. Groundhog uses no libpeas, `GModule` or `g_io_extension_point`.
- **Source size:** `src/app` 121 files / 49.6k lines; `src/ui` 149 / 50.5k; `src/store` 42 / 20.8k; `src/mls` 15 / 16.6k; `src/nip29` 10 / 10.1k; `src/media` 35 / 7.9k; `src/buzz` 23 / 7.6k; `src/relay` 15 / 4.9k; `src/net` 18 / 4.9k; `src/identity` 15 / 4.8k.
- **Startup and service ownership:** `main()` creates the `AdwApplication` (`src/main.c:389-395`); `app_startup()` creates the process-owned `GhAppServices` via `gh_app_services_new()` (`:270-276`) before the first `GhWindow`; activation builds `GhWindow` from templates and attaches services (`:231-238`, `:341-353`). The service table initializes in order and tears down in reverse (`src/app/gh-app-services.h:13-23`, `:36-40`; `.c:2741`, `:2760-2782`). The header exposes construction, `attach_window`, and **borrowed service getters** (`gh-app-services.h:47-65`): `get_settings`, `get_accounts`, `get_conversations`, `get_inbox`, `get_account_store`, `get_calls`, `get_mls_service`, `get_account_relays`, `get_buzz_service`.
- **Two aggregation points own feature services.** `gh-app-services.c` owns the service table (calls via `calls_init` at `:2649`, table entry `:2741`). `src/app/gh-app-outbox.c` separately instantiates group services against open account stores: `gh_nip29_service_new` (`:178`), `gh_buzz_service_new` (`:185`), `gh_mls_service_new` (`:256`). Both owners must change.
- **Where features are hardcoded:**
  - `src/app/gh-app-services.c` includes feature headers directly: `gh-group-ui.h` (`:94`), `gh-buzz-ui.h` (`:95`), `gh-mls-ui.h` (`:101`), `gh-poll-ui.h` (`:102`), `gh-attachment-ui.h` / `gh-attachments.h` (`:116-117`), `gh-mls-attachment-ui.h` / `gh-mls-attachments.h` (`:126-127`), `gh-call-service.h` (`:150`), `gh-call-runtime.h` / `gh-call-ui.h` (`:158-159`), `gh-badge-service.h` / `gh-badges-page.h` (`:13-14`), `gh-draft-sync*.h` (`:18-19`), `gh-social-lists-backend.h` (`:9`), `gh-public-note-ui.h` (`:3`).
  - `gh_app_services_attach_window()` attaches each UI slice under `#if GROUNDHOG_HAVE_*` guards (`:2817-2909`); action tables are installed at `:1020-1024`, `:2298-2305`, `:2369-2376`.
  - `src/app/gh-account-ui.c:713-716` iterates a static `account_pages[]` into a `GtkStack`; `:740-753` hardcodes account actions.
  - `src/app/gh-call-ui.c:1061-1066` registers window actions and adds the call page to the root stack.
- **Compile-time gates:** about 30 `GROUNDHOG_HAVE_*` macros (most frequent in `src/`: `INBOX` 29, `SOCIAL_LISTS` 23, `OUTBOX` 21, `VOICE` 18, `ACCOUNTS` 16, `ACCOUNT_STORE` 15, `MLS_UI` 13, `BACKGROUND` 13, `CALLS` 12+6, `NEW_MESSAGE` 11, `CONVERSATION_INFO` 11, `GROUP_UI` 10, `ATTACHMENTS` 10).
- **Privacy charter checks:** `src/app/gh-features.h` is "the one list of what this build performs" among preference-controlled features; `gh_features_for_preferences(void)` (`:99`) feeds the preferences dialog (`src/ui/gh-preferences-dialog.h:73`, `:149`). `tests/check_privacy.py` (test `groundhog-privacy-static`, `CMakeLists.txt:1025-1041`) pairs that list with actual preference consumers and an exact schema allowlist; `tests/ui/test_preferences.c` asserts each row from the same values. Runtime availability must not replace these static checks.
- **Conversation flow and its existing seam.** A backend receives and validates events, then creates or restores `GhMessage` and `GhConversation` projections. `gh_conversation_store_admit()` checks the account and message policy, selects a persistence delegate, commits before updating the model, then emits `GListModel` changes and message signals. `GhConversationStore` **already has a delegate seam** (`GhConversationDelegate`, `src/app/gh-conversation-store.h:94`, `:115`), but it hardcodes group slots as `GroupDelegate groups[N_GROUP_BACKENDS]` with `enum { GROUP_NIP29, GROUP_MLS, N_GROUP_BACKENDS }` (`gh-conversation-store.c:6`, `:32`, `:139`, `:150`) and defaults other messages to the NIP-17 path.
- **The conversation model is closed over backends.** `GhConversation` is a final GObject, not an interface (`src/app/gh-conversation.h:19-20`). `GhConversationBackend` is an enum with `NIP17 = 1`, `NIP29 = 2`, `MLS = 3` whose values match the store schema (`gh-conversation.h:12-17`); the getter is `gh_conversation_get_backend()` (`.h:101`, `.c:1279`) and the property is the enum-typed `"backend"` (`.c:1422`, `:1504`). Branches on the enum appear in 24 files: `gh-conversation.c` 22, `gh-conversation-info-dialog.c` 8, `gh-app-services.c` 7, `gh-app-outbox.c` 6, `gh-poll-ui.c` 5, `gh-group-ui.c` 5, `gh-send-ui.c` 5, `gh-conversation-store.c` 5, `gh-store-nip29.c` 4, `gh-attachment-ui.c` 4, `gh-mls-ui.c` 3, `gh-conversation-menu.c` 3, `gh-mls-service.c` 3, and 11 more with 1-2 each. UI and outbox code branch separately for send, history, reactions, deletion and other operations.
- **Buzz and MLS specifics.** Buzz is not in the enum: it uses managed NIP-29 rooms, and its workspace state and tighter authorization do not make it a distinct persisted backend today. It has its own service, store slice (`src/store/gh-store-buzz.h`) and UI (`src/ui/gh-buzz-ui.c`), and the existing NIP-29 service build mixes Buzz and NIP-29 sources (`GROUNDHOG_NIP29_SERVICE_SOURCES`, `CMakeLists.txt:2284`). MLS receives Welcomes through a `GhDmInbox` sink (`gh_dm_inbox_set_welcome_sink`, `src/app/gh-dm-inbox.h:205-217`) and requires an open durable store; its Marmot state and message transactions must remain atomic.
- **Feature modules and their static targets:** NIP-29 `groundhog-nip29` (`:667`), `groundhog-nip29-service` (`:2284`), `groundhog-group-ui` (`:3036`); MLS `groundhog-mls-service` (`:2401`), `groundhog-mls-ui` (`:3133`), `groundhog-mls-media` (`:3381`), `groundhog-mls-files` (`:3411`), store `groundhog-store-marmot` (`:1330`); Buzz `groundhog-buzz-wire` (`:638`), `groundhog-buzz-ui` (`:3046`); media `groundhog-media` (`:3340`), `groundhog-voice` (`:3525`), `groundhog-web-content` (`:3743`); calls `groundhog-calls` (`:4205`), `groundhog-call-ui` (`:4239`), `groundhog-call-runtime` (`:4242`), configured by `cmake/GroundhogCalls.cmake`; plus badges (`:4006`), draft sync (`:4037-4042`), social lists (`:3965`, `:4030`), public notes (`:1297-1303`, `:3200`), reports (`:3974-3977`).
- **Migration runner.** `GhStoreMigration` is `{ version, description, sql }`; `store_migrate(store, from_version, label, error)` (`src/store/gh-store.c:1383-1418`) runs each entry as a static SQL string inside `BEGIN IMMEDIATE`, after `store_configure()` has already set and read back `PRAGMA foreign_keys=ON` (`gh-store.c:1309`, `:1323`). It takes no `GCancellable`. `PRAGMA foreign_keys` is a no-op inside a transaction.
- **Schema objects that reference `conversations` from elsewhere.** Triggers on `messages`: `messages_admit_seq` (`gh-store-schema.c:309`), `messages_keep_read_marker` (`:315`), `messages_buzz_cleanup` (`:545`). `outbox` is referenced by `messages.outbox_id` and `outbox_events.outbox_id`.
- **Numeric backend literals outside the 24-file enum inventory.** The store has its own `GhStoreBackend` enum (`gh-store.h:293-297`). Every outbox writer binds `outbox.backend` from it, derived from the row's conversation (`gh-store-nip29.c:460`, `gh-store.c:3470`); `gh_store_outbox_list_unfinished` filters on it (`gh-store.c:3817-3821`). SQL literals: `backend = 3` in `gh-store-media.c:332`, `:416`, `:445`; `SELECT id,backend FROM conversations` in `src/app/gh-message-policy.c:464`.
- **Persisted derived room key.** `CASE WHEN c.backend = 3 THEN 'mls:' || c.backend_key ELSE c.backend_key END` (`gh-store-reactions.c:17-18`, duplicated at `gh-store.c:2939-2940`) is stored in the `room_id` columns of the three reaction tables (`gh-store-schema.c:385-405`). `backend_key` formats (`gh-store.h:349-351`): NIP-17 is the sorted lowercase hex participant set joined by commas; NIP-29 is the normalized relay URL, `0x1f`, group id; MLS is the hex MLS group id.
- **Calls already link the conversation model:** `groundhog-calls` links `groundhog-conversations`, `groundhog-account-relays` and `nostr_nip59_core` (`CMakeLists.txt:4205-4211`).
- **Store.** `GhStore` opens SQLCipher on a worker and transfers the connection for single-threaded use. Schema lives in `src/store/gh-store-schema.c`: `conversations.backend INTEGER NOT NULL CHECK (backend IN (1,2,3))` with `UNIQUE (backend, backend_key)` (`:27-40`), a second `backend INTEGER NOT NULL` column on the outbox table (`:77`), index `conversations_by_backend_key` (`:392`), and `G_STATIC_ASSERT(G_N_ELEMENTS(migrations) == GH_STORE_SCHEMA_VERSION)` (`:569`). `GH_STORE_SCHEMA_VERSION` is 16 (`gh-store.h:830`); a newer store fails with `GH_STORE_ERROR_NEWER_SCHEMA` (`gh-store.h:67`); `GH_STORE_MAX_VALUE_SIZE` is 32 MiB (`gh-store.h:94`). Per-feature slices live in core: `gh-store-nip29.c`, `gh-store-mls.c`, `gh-store-marmot.c`, `gh-store-buzz.h`. Link order matters: `groundhog_store_link_sqlcipher_first` (`CMakeLists.txt:1226`, applied at `:1253` and to store tests).
- **Secrets in process:** `GhStoreKey` owns key custody (`src/store/gh-store-key.h`; `gh_store_key_dup_sqlcipher_key` at `:89`); MLS state (`src/mls/gh-mls-service.c`, `groundhog-store-marmot`); NIP-46 credentials (`groundhog-nip46-credentials`, `:1144`). The account controller exposes signer state and identities (`src/app/gh-account-controller.h:118-147`), including `get_generation` and `get_cancellable`, which define the per-account lifecycle boundary.
- **GSettings:** one schema, `org.nostr.Groundhog` (`data/org.nostr.Groundhog.gschema.xml:11`), holding feature-specific keys next to core ones: `buzz-share-presence-default`, `buzz-share-typing-default`, `only-join-verified-mls-groups`, `mls-legacy-key-packages`, `default-dm-protocol`, `allow-calls-from-unaccepted`, `call-stun-servers`, `call-turn-url`, `call-turn-username`, `call-relay-only`, `blossom-servers`.
- **Tests and sanitizers:** 158 `add_test(` registrations; `groundhog-gtk-lsan` (`:267-272`); LSan is enforced on Linux (`:2489-2491`), and `AGENTS.md` forbids suppressing Groundhog's own leaks. A testing build installs a test-only D-Bus control interface and refuses `install` (`:887`).
- **Packaging:** channels `flatpak | deb | rpm | arch | nix | source` (`:891-893`); Flatpak manifests under `gnome/groundhog/packaging/flatpak`, `apps/gnostr/flatpak`, `packaging/flatpak`. Install today is the binary, desktop/service/metainfo files, one gschema and icons (`:906-920`), plus bundled `nostr_gtk_portable` and `nostr_gobject` on Linux (`:3847-3856`). macOS conditionals exist throughout. Neither app has a `--safe-mode` option today.

### 4.3 Shared libraries and host candidates

- **`nostr-gobject/`:** target `nostr_gobject`, output `libnostr-gobject-1.0`, SOVERSION = major (`CMakeLists.txt:16-18`, `:180-199`), version 3.1.1 unreleased, pkg-config `nostr-gobject-1.0`, optional GIR `GNostr-1.0` (`NOSTR_GOBJECT_ENABLE_GIR`, default OFF, `:421`). No GTK dependency. Public headers under `include/nostr-gobject-1.0/` cover event/filter/keys, `nostr_pool.h` / `nostr_simple_pool.h` / `nostr_relay.h` / `nostr_subscription.h`, `nostr_store.h` / `storage_ndb.h` / `gn-ndb-sub-dispatcher.h`, `nostr_event_bus.h`, `gnostr-signer-bridge.h`, `gnostr-identity.h`, `gnostr-app-bridge.h`, `gn-blossom-client.h`, and list/mute services. Nothing named plugin or extension exists. `gnostr-app-bridge.h` and `gnostr-signer-bridge.h` are existing process-global host-callback seams.
- **`nostr-gtk/`:** two targets: `nostr_gtk_portable` → `libnostr-gtk-portable-1.0`, alias `NostrGtk::Portable` (`CMakeLists.txt:224-281`), and the full `nostr_gtk` → `libnostr-gtk-1.0` (`:287-295`); version 2.0.2 unreleased; optional GIR `GNostrGtk-1.0` (`:363`). Groundhog requires only `NostrGtk::Portable` (`gnome/groundhog/CMakeLists.txt:1521-1524`).
- **Hosts.** Gnostr and Groundhog are the two full hosts. `gnome/nostr-share` (a CLI plus a libadwaita dialog, version 0.1.0) and `gnome/nostr-seal` (a CLI plus optional `nostr-seal-gtk`, version 0.1.3) also link `nostr-gobject`. `apps/grotto` and `gnome/grotto-panels` link neither shared library and are out of scope; grotto-panels is a widget library with a descriptor table (`grotto_panels_get_descriptors()`), not a plugin loader. Libraries never start plugin engines. WI-0 verifies the app target inventory.
- **Versioning rules** (`AGENTS.md` "Component versioning"; `VERSION_MANIFEST.md:413-450`): plugins are named as a public surface; every affected independently releasable component needs a recorded decision; breaking a `0.x` component is MINOR. Declared versions today: nostr-gobject 3.1.1, nostr-gtk 2.0.2, marmot-gobject 1.5.2, gnostr 0.2.1, groundhog 0.14.0, nostr-share 0.1.0, nostr-seal 0.1.3.
- **Export conventions:** `cmake/NostrcVisibility.cmake` provides `nostrc_generate_export_header`, `nostrc_library_visibility`, `nostrc_internal_visibility`, `nostrc_module_visibility`; export macro names are library-specific by rule (`:78-80`).

### 4.4 Prior art

- `docs/plans/groundhog-gnome-messaging-2026-09-25.md:84-90`, `:171-177`: Groundhog was deliberately planned as a standalone app on shared libraries with **no linkage to Gnostr plugins**, porting app-layer services rather than linking Gnostr, to avoid private UI/plugin dependencies. Shared-service extraction was left as a later step; this plan is that step.
- `docs/plans/groundhog-cordn-support-2026-11-11.md:5-18`: Cordn proposed as a fourth conversation backend, layered codec/core → service/persistence → UI adapter → widgets (also cited by `groundhog-buzz-relay-support-2026-12-07.md:122-126`). That layering is the plugin cut line.
- `docs/plans/nip-29-gnostr-plugin-2026-05-18.md:1-14`: NIP-29 shipped in Gnostr as a bundled, disabled-by-default libpeas plugin on the existing interfaces.
- `docs/plans/README.md:1-11`: the plan index records plan, status (`plan-only`, `partial`, `landed`, `superseded-by <ref>`, `in progress`), primary bead and shipped commits.
- Beads: no existing keeper for a shared plugin interface or Groundhog plugins. Adjacent: `nostrc-hg1n` (open, Gnostr plugin test); `nostrc-h3kh` (open, Groundhog AppImage/GStreamer plugins, an unrelated mechanism).
- Recent commits on the Gnostr plugin API: visibility hardening (`c599f682a`, `0927cdabe`), NIP-46 header/build integration (`160f9df58`), NIP-77 link correction (`c123bd39f`).

### 4.5 libpeas 2 facts the design depends on

- `PeasEngine` has a process default, but apps can create their own with `peas_engine_new()` or `peas_engine_new_with_nonglobal_loaders()`. It is a `GListModel` of `PeasPluginInfo` (a GObject in 2.x). `PeasExtensionSet` is also a `GListModel`.
- libpeas 2 removed `PeasActivatable` and libpeas-gtk (`PeasGtkPluginManager`). Hosts define their own interfaces and management UI.
- `.plugin` keys: `Module`, `Loader`, `Name`, `Depends`, `Hidden`, `Builtin`, `Embedded`, `Version`, `Authors`, `Website`, `Help`; app-defined `X-` keys via `peas_plugin_info_get_external_data()`. `Depends` loads dependencies first and unloads them after; cycles are undefined.
- `peas_engine_add_search_path(module_dir, data_dir)` appends; the prepend API was removed. **Precedence for duplicate module names across paths is undocumented.** This design never relies on it: the host gives the engine only pre-admitted leaves (section 5.3).
- Loaders: C, Python 3 (`python`), Lua, GJS. Non-C loaders need `peas_engine_enable_loader()` and an introspectable host API with an installed typelib.
- Unloading does not guarantee the module is unmapped; GTypes from a `GTypeModule` are never unregistered. Dynamic types registered through `peas_object_module_register_extension_type()` are the unload-aware pattern.
- libpeas provides **no** API versioning, ABI check, sandbox or permission system. GNOME Builder's `X-Builder-ABI` descriptor key is the established convention for host-enforced ABI gating.
- Flatpak can mount third-party plugins through extension points (`add-extensions`). That is packaging, not isolation. Details are unverified and are checked in WI-12.

## 5. Design

### 5.1 ABI home and SDK

| Option | Benefit | Cost | Decision |
|---|---|---|---|
| (a) Headless contracts in `nostr-gobject`, UI in `nostr-gtk` | Familiar layering; reuses installed namespaces | Two ABI owners; the portable/full GTK split; existing static and executable-link contracts would leak into plugin packaging | Reject |
| (b) Dedicated plugin library | One owner for interface types, ABI policy and loading; the same SDK serves headless and GTK hosts; no dependency on existing archive arrangements | One new runtime/SDK package | **Select** |
| (c) Promote Gnostr's API largely as-is | Lowest initial source churn for its modules | Freezes unused and Gnostr-specific methods, a GTK dependency, raw host objects, and weak ownership assumptions | Reject; reuse the working implementations behind adapters |

- **Names.** Component and directory `nostr-plugin/`, version **1.0.0**. CMake target `nostr_plugin`, exported target `NostrPlugin::Plugin`, CMake package `NostrPlugin`, pkg-config `nostr-plugin-1.0`. Shared only: output `nostr-plugin-1.0`, ELF SONAME `libnostr-plugin-1.0.so.1`, Mach-O install name `@rpath/libnostr-plugin-1.0.1.dylib`, `SOVERSION 1`. Headers install under `include/nostr-plugin-1.0/`; umbrella `nostr-plugin.h`; export header `nostr-plugin-export.h`; export macro `NOSTR_PLUGIN_API`. C symbols use the `nostr_plugin_` prefix; GTypes use `NostrPlugin*`.
- **Dependencies.** GLib/GObject/GIO and `libpeas-2`; GModule where needed for entry-point declarations. No link to GTK, libnostr, `nostr-gobject` or `nostr-gtk`. The UI header forward-declares `GtkWidget`; host and module own their GTK linkage. Public event and filter representations are **UTF-8 JSON**, not app structs or libnostr pointers.
- **Loaders.** C loader only in the 1.x baseline. **No GIR or typelib is installed.** Keep ownership annotations in headers; do not add this API to either existing GIR. Do not enable Python, GJS, Lua or libpeas embedded plugins.
- **Single owner of types.** One DSO defines the GTypes and wrappers. A module links directly to it, contains no SDK implementation sources and no app-executable imports, and exports only `peas_register_types`. The loader registers one dynamic extension type against `NostrPlugin`; optional interfaces are implemented on that same instance.
- **Portability claim, stated precisely.** A binary can run in both hosts on the same platform and architecture, with compatible dependencies and the services it requires. A module that requires a host-specific contract is intentionally not portable to a host that lacks it.

### 5.2 Shared interfaces

These are interface shapes, not implementations. Conventions:

- `*_async` takes `GCancellable`, `GAsyncReadyCallback` and callback data; the paired `*_finish` takes the originating receiver, `GAsyncResult` and `GError **`.
- Inputs are borrowed for the call and copied or referenced before asynchronous return. Strings, arrays, bytes and objects returned as results are owned unless described as borrowed. Arrays own their elements.
- All public object layouts other than GObject interface structs are opaque.
- Service interfaces have one vfunc per operation, with public validating wrappers.

| Type / header | Contract |
|---|---|
| `NostrPlugin` / `nostr-plugin.h` | Required GObject interface. `activate(context, cancellable, error) → gboolean`; `deactivate(reason) → void`. Both run on the main context, synchronously and without blocking. Activation may register work but must not await I/O. `deactivate` runs exactly once after every entered activation, including a failed one. Reasons: `DISABLED`, `SHUTDOWN`, `ACTIVATION_FAILED`. Account changes do not deactivate the app-level instance. **No metadata vfuncs:** the descriptor is the authority before and after code loads. |
| `NostrPluginInfo` / `nostr-plugin-info.h` | Immutable host-owned GObject snapshot with getters for module ID, name, description, authors, release version, required ABI major/minor, required and optional capability lists, dependencies, origin (`BUNDLED`, `SYSTEM`, `USER`, `DEVELOPMENT`), desired enablement, runtime status, and a sanitized diagnostic. String and vector getters borrow for the snapshot's lifetime. When status changes, the host replaces the snapshot in the catalogue `GListModel`. |
| `NostrPluginHostContext`, `NostrPluginAccount` / `nostr-plugin-context.h` | Final GObjects. One context per activation owns the immutable plugin ID and host ID, service references, activation cancellation, and the current optional account snapshot. `get_plugin_id`, `get_host_id` borrow. `dup_account() → account or NULL`. `dup_service(id, min_revision, expected_gtype, error) → GObject`. `dup_cancellable()` returns an owned ref. Account snapshot getters return public key, generation, and an owned cancellable. Signal `account-changed` is emitted on the context after the old authority is revoked and the published snapshot replaced; `NULL` means no account. A snapshot never retargets. |
| `NostrPluginRelay` / `nostr-plugin-relay.h` | Host interface. `dup_relay_urls() → GStrv`. `publish_async/finish(signed_event_json, optional relay URLs) → array of publish receipts`. `query_async/finish(query) → array of relay events`. `subscribe(query, callback, data, destroy, error) → NostrPluginSubscription`. A query owns nonempty filters and, when explicit routing is requested, explicit relay URLs. A receipt owns URL, status (`ACCEPTED`, `REJECTED`, `UNAVAILABLE`, `TIMED_OUT`) and optional reason; `ACCEPTED` means the relay sent `OK true`. A relay-event result owns URL and event JSON. Queries preserve provenance and do not implicitly write to local storage. A finite query succeeds only with a complete requested result; terminal or incomplete queries report a `GError`, never an apparently complete empty result. |
| `NostrPluginSubscription` / `nostr-plugin-relay.h` | Host-created final handle; `close()` is idempotent. Typed callbacks receive borrowed notices: `EVENT` (event JSON and optional relay URL), `EOSE` (relay URL), `CLOSED` (relay URL and optional reason), `ERROR` (borrowed error). Local subscriptions emit only `EVENT` and terminal `ERROR`. A relay `CLOSED` is relay-specific, not closure of the whole handle. The host keeps its existing filter, AUTH, reconnection and dedup policy; raw provenance permits the same event from different relays. No delivery is queued after closure; destroy data runs exactly once, after any executing callback returns. |
| `NostrPluginEventStore` / `nostr-plugin-event-store.h` | Host interface. `query_async/finish(filter_json, limit) → query result` owning an array of event JSON and a `truncated` flag. `lookup_async/finish(event_id_hex) → event JSON, or NULL without error when missing`. `subscribe(filter_json, callback, data, destroy, error) → subscription`. The caller's `limit` is clamped to a host ceiling; when either bound cuts the result, `truncated` is set, so a capped result is never presented as complete (the same rule as relay queries). No main-thread database transaction, no implicit network query, no database handle. Subscriptions are live notifications; callers request history explicitly and deduplicate overlap by event ID. |
| `NostrPluginSigner` / `nostr-plugin-signer.h` | Host interface. `sign_async/finish(account, unsigned_event_json) → signed event JSON`. `nip44_encrypt_async/finish(account, peer_hex, plaintext GBytes) → ciphertext UTF-8`. `nip44_decrypt_async/finish(account, peer_hex, ciphertext) → plaintext GBytes`. Self operations pass the snapshot's public key as peer; text convenience belongs at the call site. Preserve existing signer policy, consent, support for established byte and text formats, input bounds and secret handling. Never expose credentials, proxy objects, keys, or an unrestricted way to select another account. |
| `NostrPluginData`, `NostrPluginSettings` / `nostr-plugin-data.h` | Host interfaces. `get_async/finish(key) → GBytes, or NULL without error`. `put_async/finish(key, bytes) → gboolean`. `remove_async/finish(key) → gboolean` (missing is success). The provider binds namespace and storage scope at creation; the caller cannot override them. `open_settings(schema_id, error) → GSettings` accepts only the module's namespace and an installed schema, and is for non-sensitive global preferences. A missing schema is `NOT_FOUND`, not a fatal GSettings constructor abort. Groundhog's public plugin data is account-scoped, encrypted, and unavailable without a writable durable store. |
| `NostrPluginUiExtension`, `NostrPluginUiHost` / `nostr-plugin-ui.h` | Optional extension vfuncs: `create_menu(context, slot_id, optional GVariant target) → GMenuModel`; `create_settings(context) → GtkWidget`; `create_decoration(context, slot_id, event_json) → GtkWidget`; `list_panels(context) → array of NostrPluginPanel`; `create_panel(context, local_id) → GtkWidget`. All synchronous; `NULL` means no contribution. A panel value has ID, label, optional icon, auth-required flag, and a signed order hint. Host service: `dup_parent_window() → GtkWindow or NULL`; `register_actions(GActionGroup, error) → revocable registration`. The provider tracks windows weakly; returned refs must not be retained across activations or used after detach. The host sinks floating widget refs, owns parenting and unparenting, and scopes panel IDs and actions by module ID. Slots are documented strings, not host structs or arbitrary `gpointer`. |
| `NostrPluginHost`, `NostrPluginRegistration` / `nostr-plugin-host.h` | Final objects. The app constructs one host with its app ID, ordered catalogue roots, service factories, app-owned enable/trust settings, and main context. Host API: `discover(error)`, `get_catalogue()`, `start_enabled()`, `set_enabled(id, enabled, error)`, `approve(id, fingerprint, error)`, `revoke(id, error)`, `set_account(snapshot-or-NULL)`, `shutdown_async/finish()`. The host adapter registers service factories at startup; they construct per-activation service objects, optionally with account-scoped authority. Registration handles close idempotently; the host closes all outstanding handles on rollback and disable. The host publishes the active instance to UI adapters internally, never through a process-global engine. |

**Service errors.** A service lookup returns `NOT_SUPPORTED` for an unavailable or revision-mismatched service, `PERMISSION_DENIED` when the capability was not declared or not approved, and `CLOSED` after revocation. Operations use `INVALID_ARGUMENT` for malformed inputs, `NOT_INITIALIZED` for a missing account or store, and `CANCELLED` for interrupted operations. Meaningful lower-layer failures are preserved without exposing sensitive payloads.

**Legacy compound helpers** are split into compositions where the semantics match: sign, then publish; request history by finite query or scoped subscription, then ingest explicitly only through a supported host adapter. Gnostr's **existing ingest behaviour** is preserved for plugins that depend on it through a Gnostr-only request-and-ingest service (section 5.5). That path must not silently become a read-only query.

**Freeze gate.** Before freezing 1.0, reconcile every live legacy context call and every host UI call against the table above. This inventory is a gate, not permission to carry the old header over. Where a required behaviour is app-specific, it goes in that app's extension contract, not the shared ABI. `GnostrAppBridge` and `GnostrSignerBridge` in `nostr-gobject` stay unchanged; reuse their underlying services where the contracts fit, but not their process-global registration as plugin authority.

**When the ABI freezes.** `nostr-plugin` stays `Unreleased` at 1.0.0 while it lands. The freeze takes effect when `nostr-plugin-v1.0.0` is published, which must not happen before WI-4 (Gnostr) and WI-6 (Groundhog calls) have exercised the interfaces through real hosts. Until then, contract fixes fold into the unreleased 1.0.0.

**Services provided by modules are not in the 1.0 ABI.** In 1.0, capability IDs name host services only, and a module exports only `peas_register_types`. A module cannot publish a service to another module through the shared SDK. The three inter-module edges this plan needs are all inside Groundhog's bundled cohort and use a private facility (section 5.6). A public provider mechanism can be added later as an additive 1.x interface; the descriptor key name `X-Nostr-Plugin-Provides` is reserved for it and is rejected as unsupported in 1.0. See open question 5.

### 5.3 ABI checks, discovery and trust

**ABI.**

- `NOSTR_PLUGIN_API_MAJOR` and `NOSTR_PLUGIN_API_MINOR` start at `1` and `0`. `nostr_plugin_api_check_version(required_major, required_minor)` requires exact major and runtime minor >= required minor.
- The descriptor must carry `X-Nostr-Plugin-ABI=1.0`, parsed as two canonical decimal unsigned components with no trailing text. The build generates it from the module's minimum API requirement.
- The host checks the descriptor **before any native entry point runs**, and the module checks its compile-time minimum in registration before registering the extension type. A module that registers no base extension fails activation. Neither check makes an invalid native binary safe.
- Frozen for the life of major 1: interface sizes and slot offsets, enum values, transfer and callback semantics. Additive changes use new interfaces, new functions, or reserved slots with defaults. An incompatible change takes a new major, a new SONAME, and a new header and pkg-config namespace.
- Compatibility is tested with an **old compiled fixture against a newer compatible runtime**. Recompiling the fixture does not count.

**Descriptors.** Normal libpeas metadata plus `X-Nostr-Plugin-Requires` and `X-Nostr-Plugin-Optional`: semicolon-separated capability IDs of the form `namespace/name@revision` (positive decimal revision). Empty lists are omitted.

- Initial shared IDs: `nostr/relay@1`, `nostr/event-store@1`, `nostr/signer@1`, `nostr/nip44@1`, `nostr/data@1`, `nostr/settings@1`, `nostr/ui@1`. Signing and NIP-44 share one interface but are independently gated operations.
- Host-specific IDs use the app's namespace (for example `gnostr/navigation@1`, `groundhog/backend@1`).
- An unknown or missing **required** ID blocks the module. An unknown **optional** ID is shown as unavailable and is never granted. Known optional capabilities are included in trust review. An undeclared capability is denied through the API.
- `Builtin` and `Hidden` are not authority signals.

**Catalogue.** Each host owns its own `PeasEngine` and gives it only accepted leaves. Descriptors are discovered and validated **as data first**, never by attempting to load them. Each app uses its own namespace, with one descriptor and its same-named native module per leaf:

| Origin | Root |
|---|---|
| Bundled | `${CMAKE_INSTALL_LIBDIR}/<app-slug>/plugins/1/<module>/`, descriptor beside the library, data and assets in that leaf. Configured prefix for native installs; bundle-relative root for relocatable packages. |
| System additions | Administrator-managed roots with the same layout. Not default-enabled and not auto-trusted. |
| User | `$XDG_DATA_HOME/<app-slug>/plugins/1/<module>/`. Inside Flatpak this is the app's sandbox XDG data home. |
| Packaged extension | `/app/extensions/nostr-plugins/<extension>/<module>/` inside the app sandbox. |
| Development | Explicit build and test roots only; no wildcard search of the working directory. `GNOSTR_PLUGIN_PATH` and the enablement environment overrides are development/test inputs, not production trust bypasses. |

The old Gnostr roots (`~/.local/share/gnostr/plugins`, `/usr/share/gnostr/plugins`, `/usr/local/share/gnostr/plugins`) are kept as **recognition-only** for legacy diagnostics, never as native load paths.

Admission rules:

- The build compiles and installs a catalogue of **bundled IDs and their expected leaves**. Only matching leaves in the app-owned distribution root qualify as bundled.
- Canonicalize and deduplicate identical roots. Require confined descriptor and module paths, matching leaf and module IDs, and the supported loader. Malformed leaves never enter the engine.
- Paths are enumerated in sorted order for stable display, **not** for precedence.
- Duplicates: a unique bundled leaf (authenticated by install provenance) keeps its ID, and its external duplicates are rejected and diagnosed. Without that bundled leaf, **all** candidates for a duplicated ID are rejected.
- Dependencies are resolved among admitted descriptors. Missing, incompatible, cyclic or unapproved dependencies are rejected before libpeas sees a load request. Activation is dependency-first in stable module-ID order; release is the reverse. Dependencies shared by enabled modules are retained. Disabling a required dependency is refused until its dependents are disabled.
- Verify that the libpeas version in use does not look outside an admitted leaf and that its own `Depends` handling cannot bypass host preflight.

**Enablement and consent.**

| App | Keys |
|---|---|
| Gnostr (`org.gnostr.Client.plugins`) | Keep `enabled-plugins` (`as`); add `trusted-plugins` (`a{ss}`, default `{}`). Gnostr retains its existing defaults. |
| Groundhog (`org.nostr.Groundhog`) | Add `plugin-enabled` and `plugin-disabled` (`as`, default `[]`) and `plugin-trust` (`a{ss}`, default `{}`). The effective desired set is packaged defaults plus explicit enables minus explicit disables. Bundled defaults match the features the existing build delivers. |
| Share, Seal | `enabled-plugins` and `trusted-plugins` in each app's settings, empty defaults. |

No account identifiers or content appear in any plugin setting.

- Bundled code is trusted as part of the installed app. Every other origin starts disabled.
- Before loading a non-bundled module, the app shows the requested capabilities and requires confirmation that the code runs with the app's access.
- Consent is stored per app and module ID against a **fingerprint of the descriptor and module bytes**. It is rechecked at load and requires review after a change. This detects replacement for consent purposes; it does not defend against a malicious same-user filesystem race or an independently compromised dependency.
- Consent never transfers silently across apps or from an old Gnostr plugin.
- Revocation removes approval and stops normal dispatch immediately; the UI recommends a restart to remove still-mapped code.

**Observable states.** `DISABLED`, `NEEDS_TRUST`, `BLOCKED`, `STARTING`, `ACTIVE`, `STOPPING`, `FAILED`. `BLOCKED` carries an incompatibility, duplicate, dependency or capability reason. Desired enablement is tracked independently of runtime state.

| Situation | Behaviour |
|---|---|
| Explicit enable | Persists only after successful activation **and** a successful settings write. If the write fails, unwind the activation. |
| Previously desired module now missing or failing | Stays desired, shown as unavailable; not retried again in the same session. |
| Dependency activation fails | Roll back only the instances started for that request. |
| Disable while persistence fails | Access stops anyway; report that the change could not be saved. |
| Explicit persistent transition | Check settings writability first. |
| Settings backend missing | Bundled defaults only; report that changes cannot persist. |

**What native code can do, stated honestly.** A native module can crash or hang the **whole app** during registration, activation or later, can read process memory, can bypass the API, and can use ambient IPC and network authority. Capabilities, Flatpak packaging and fingerprint checks do not isolate it, and the UI and documentation must not claim otherwise. Groundhog's process may hold plaintext, MLS state and signer access even though its store is encrypted at rest. No public service returns `GhStore *`, `sqlite3 *`, raw keys, MLS objects, signer credentials, or private relay objects. Logs carry module ID, phase, stable reason code and sanitized detail only.

**Recovery.** Every host accepts `--safe-mode` at startup: it skips all module registration and activation without changing saved settings, and lets the user disable or revoke modules from there. There is no automatic crash attribution.

### 5.4 Lifecycle and dispatch

- **Threading.** All engine operations, registrations, model notifications, and widget creation and destruction run on the owning app `GMainContext`. Workers may do host-owned I/O; delivery returns to the owning context. Async completion happens exactly once, including on cancellation, and never inline. Results are tied to their initiating operation, activation and account generation. Cancellation cannot undo a committed store transaction or recall a published event.
- **Activation scope.** Activate once per enabled module per app process, independent of windows. App-scoped services can exist while signed out. Scoped calls fail when their account or store is not ready. Window absence returns `NULL`; it never creates a window implicitly. UI attaches on each window's readiness, keyed uniquely by `(activation, window, contribution ID)`. A duplicate attach is a no-op; closing a window detaches that window only. Gnostr's existing main-window setter may remain as a single-window adapter.
- **Account change, lock, or store replacement.** In order: mark the old scope closed; cancel its operations; detach account UI and feature hooks; stop account runtimes; drain work that still borrows the old store **before** the store closes. Use the controller generation plus a host activation/store epoch so that reopening the same account cannot accept stale work. Publish the new scope only after the core model and an eligible store are ready. This needs an explicit **pre-close hook in `GhAccountStore`**: a post-change notification alone cannot protect borrowed state. Replays and late completions from the previous scope must not mutate the new model.
- **Disable and shutdown.** Stop entry points and detach widgets, actions and subscriptions first; invalidate the context and cancel; call `deactivate`; wait asynchronously for owned callbacks, sources, workers and all registered borrows to retire; release the instance. During the drain the module is `STOPPING` and no second instance starts. Teardown cleanup may close registrations but may not begin work. Modules stop in reverse activation order, before dependent host services are torn down. No nested main loop and no blocking join on the GTK thread. `gh_app_services_free()` remains the final teardown after an added async quiesce step; `main.c` quit and background paths hold the app through completion.
- **Unloading.** Successfully loaded modules stay mapped for the engine's process lifetime. Ordinary disable does **not** call `peas_engine_unload_plugin`; re-enable constructs a fresh extension instance from the registered type. The engine is released at final shutdown, only after instance teardown; GTypes are never assumed unregistered. A changed binary that is already mapped requires a restart. A non-cooperative native module cannot be force-unloaded safely: leave it stopped from the host's perspective, report that restart or quit is required, and never free a resource it still borrows. LSan must prove disposal of instances and resources, not unmapping of code.

### 5.5 Gnostr cutover

**Manager.** Keep `GnostrPluginManager` as an app-side facade where it preserves existing UI callers. Delete its default-engine and extension-set ownership, the legacy context hash tables, and the API version check. The facade owns the common host and the app's UI mappings.

- The settings call uses the **active** instance instead of constructing a second one.
- `gnostr_plugin_manager_enable_plugin(manager, id, error) → gboolean` keeps its signature. `disable_plugin` becomes `(manager, id, error) → gboolean` so it can report refusal and persistence failure; adapt the panel and test callers.
- Session, sidebar registration and panel factory arguments change from `GnostrUIExtension` / `GnostrPluginContext` to the shared types.
- Preserve existing sidebar positions, auth visibility and stable panel selection. Close or remove selected pages before dropping their instances.

**Gnostr-owned contracts** (not members of the shared SDK):

| Capability | Operations |
|---|---|
| `gnostr/navigation@1` | `open_profile(pubkey)`, `open_thread(event_id)`, `open_dm(peer)`, `dup_navigation_view()`. An unavailable window or invalid target fails explicitly. |
| `gnostr/repository-browser@1` | `add_repository`, `clear_repositories`, `add_patch`, `add_issue`, with the existing typed data translated in the app adapter. |
| `gnostr/relay-ingest@1` | `request_events_async/finish` over the existing request-and-store path. |

These contracts stay **private to the bundled cohort in this release**. App-specific calls go through a same-build, refcounted adapter table retrieved from an owned private context service, not through unresolved `gnostr_*` symbols or an installed public header. The host rejects external claims to private services. (Whether to publish them for third parties is open question 1.)

**Actions.** Use scoped `GActionGroup` registration for the existing action handlers. Keep a facade dispatch entry only if a real caller remains (`dispatch_action` has no plugin callers today).

**No compatibility layer.** No compatibility SDK, aliases, duplicate old type registration, or compatibility engine.

**Service adapters.** Put the existing relay pool, store dispatcher, signer and plugin-data implementations behind the service wrappers. Keep the same module IDs and the exact Gnostr data locations and key encodings. Preserve relay selection, per-relay acknowledgement, raw event provenance and EOSE, and any live signer format semantics.

**Synchronous calls that become asynchronous.** Five legacy calls are synchronous and have no async form in the old API: `query_events` (22 call sites; opens a nostrdb transaction inline), `get_event_by_id` (3), `load_data` (7), `store_data` (5), `delete_data` (3) (`gnostr-plugin-api.h:1017-1116`). All become async in the new ABI (`query_async`, `lookup_async`, `get/put/remove_async`). WI-3 converts their callers to async continuations **before** the ABI changes, using a temporary plugin-local wrapper over the old calls that completes from an idle callback or a worker, never inline (section 5.4). WI-4 deletes that wrapper. Callers inside synchronous UI factories (`create_panel_widget`, `create_settings_page`) must render a placeholder first and populate on completion.

**Removing `GnostrEventHandler`.** For each of the eight implementations, preserve the plugin's existing explicit subscription. Before deletion, confirm the search also covers indirect registrations. If an independently live callback is found, port it to a scoped subscription with its original filters and tests. Do not introduce a global event dispatcher.

### 5.6 Groundhog host and extraction

**Host boundary.** Add `GhPluginHost` as the final app-owned adapter, initialized in the `GhAppServices` table after identity, relay, inbox/model and account-store dependencies. It owns the common host, the backend registry, window registrations, and account runtime records.

Core keeps: NIP-17 inbox/send/outbox, the notifier, the conversation model, retention and forget, privacy and consent policy, identity, networking, and key custody. The principle is to **move optional behaviour, not data custody**.

**Share and Seal.** They integrate discovery, safe mode, consent and the common management-view conventions, registering only the services each app actually has. They do not emulate a conversation store or a generic signer. (Whether they should host at all in this delivery is open question 2.)

**Backend contract.** `GhBackendRegistry` is a main-context final GObject owned by `GhPluginHost`, holding one account-scoped registration per canonical ID and generation. Core registers NIP-17 through the same dispatch path. `GhBackendProvider` is a Groundhog extension, not a shared Nostr type.

`groundhog/backend@1` is offered through a separate Groundhog host contract header and library target `Groundhog::PluginContract` (`groundhog-plugin-contract-1`, SOVERSION 1, version follows Groundhog), with stable revisioned interfaces independent of private bundled plumbing. Groundhog's feature headers and private core headers are not installed.

| Operation | Contract |
|---|---|
| `describe() → backend descriptor` | Immutable ID, display label, operation flags: `CREATE`, `SEND`, `REACT`, `DELETE_REMOTE`, `OLDER_REMOTE`, `INFO`, `ATTACH`. An advertised flag must have its operation. Core handles local history, read state and local deletion. |
| `start_account(scope, cancellable, error) → runtime` / `stop_account(runtime)` | Starts synchronously without waiting on I/O. The scope supplies the public account snapshot and constrained admission and storage handles; the runtime belongs to the account epoch. Cancellation and draining follow host rules. Duplicate IDs, or an external claim to a core or bundled reserved ID, are rejected. |
| `list_rooms_async/finish`, `create_room_async/finish` | Return owned arrays of room projections, or one projection on creation. A projection has backend-local room ID, title/fallback, optional participants, and direct/request attributes. No `GhConversation *` crosses the installed contract. Core restores committed rooms; enumeration adds and reconciles provider projections and never deletes unseen durable rows. |
| `send_async/finish`, `react_async/finish`, `delete_remote_async/finish` | Inputs are the backend-local room ID, a bounded message body or target ID, and operation-specific options. For bundled providers, `send` and `react` return an owned operation ID on durable queue acceptance, which is not a delivery receipt; completion and status flow through the existing outbox projection. **Public providers have no durable outbox in `@1`:** their `send` and `react` are attempt-and-report, the returned operation ID identifies an in-memory attempt, and core stores no outbox rows for them (open question 6). A missing flag fails `NOT_SUPPORTED`; it never routes to a different backend. |
| `load_older_async/finish` | Remote continuation only; core pages stored messages first. Returns completion or partial status and admits results through the same admission sink. `INFO` and `ATTACH` use the window contribution contract below. |
| Core admission and data service | `ensure_room(projection, error)`, `admit(message projection, optional transport ID, error) → admission result`, `update_room(projection, error)`. Synchronous on the account context under existing store transaction rules. A message projection includes room ID, message ID, sender, timestamps, kind, body, raw JSON and provenance, within existing host bounds. Results: `NEW`, `DUPLICATE`, `HIDDEN`, `REJECTED`, `FAILED`. Backend ID and account are bound to the sink, not taken from caller-supplied fields. The host validates untrusted input before writing. Statement execution and raw storage handles are not exposed. |

**Private runtime for bundled providers.** Add a private, exact-build support DSO, `groundhog-feature-runtime`, shared by the executable and the bundled modules.

- Move into it the common object files that actually cross the boundary: account/relay/net objects, store and model, core widget types, policy, and narrow existing store adapters. Reuse existing sources; do not whole-archive the static graph into every module.
- It may expose explicitly annotated, private same-build functions to bundled modules. It is not an SDK and not a general executable export.
- Compile private cohort checks into the catalogue and the modules so that a stale packaged module is rejected.
- Verify the real closure with link maps before moving it. Preserve **one** SQLCipher binding (`groundhog_store_link_sqlcipher_first`), **one** GType owner, and **one** copy of process-global session state.
- Public providers use only value projections and the public Groundhog contract. Bundled providers may use existing typed services and store transactions through the private runtime.

**Services between bundled modules.** Three edges need one module to serve another: Buzz uses NIP-29's managed-room extension (required), and MLS and Buzz use media (optional). Core cannot call module symbols, and the shared SDK has no provider mechanism in 1.0, so `groundhog-feature-runtime` carries a private, same-build provider registry owned by `GhPluginHost`:

- A bundled module registers a typed provider object during `activate`. The host revokes it automatically **before** that module's `deactivate`.
- Consumers look providers up by ID and receive `provider-added` and `provider-removed` notifications on the main context, so an optional consumer binds when the provider activates later and unbinds when it stops first.
- A consumer holding a reference after revocation gets `CLOSED` from every operation, as with host services.
- Required providers are also declared in the descriptor's `Depends`, which gives dependency-first activation and reverse release (section 5.3). Optional providers are late-bound and never declared in `Depends`.
- External modules cannot register or look up private providers.

**Exercising and freezing the public contract.** Because every bundled provider uses the private runtime, WI-8 adds a fixture backend module built **only** against the staged, installed `Groundhog::PluginContract`, parallel to WI-2's installed-SDK consumer. It exercises room projection, admission with each result code, attempt-and-report send, absent-provider display, and re-enable. The contract's SOVERSION 1 freeze takes effect at the Groundhog 0.15.0 release, after WI-9 and WI-10 have run against the registry, not when WI-8 merges.

**Backend dispatch changes in core.**

- Core consults the registry, not type checks on services.
- `gh_conversation_get_backend() → GhConversationBackend` becomes `gh_conversation_get_backend_id() → const gchar *` (borrowed). The GObject property `backend` becomes the immutable string property `backend-id`.
- Message construction, admission and restore take an explicit backend ID, not a guessed room format.
- Replace `groups[N_GROUP_BACKENDS]` in `gh-conversation-store.c` with registrations keyed by ID, keeping the existing persistence delegate / data / destroy lifetimes. `set_backend_delegate` and `clear_backend_delegate` take an ID plus the matching registration and epoch, not a nullable fallback to NIP-17.
- Room identity is scoped by `(backend ID, backend-local room ID)`; indexes and operations are scoped by the room or message scope they need. Convert room-only call sites in the same step. Preserve explicitly global NIP-17 seen/wrap lookups in the NIP-17 adapter.
- **Derived room keys.** Generalize the persisted room-key expression without migrating stored values: NIP-17 and NIP-29 stay unprefixed, MLS keeps `mls:`, and every other backend's key is `<backend_id>:<backend_key>`. The ID grammar in section 5.7 requires a dot before the colon, which no hex participant set, `mls:` key, or relay-URL key has, so the namespaces cannot collide. Define the expression once and use it at both existing sites (`gh-store-reactions.c:17-18`, `gh-store.c:2939-2940`) and in `gh-store-buzz.c`. Admission rejects a room key that does not match its bound backend's form. See open question 7.
- Convert the numeric SQL literals outside the enum inventory in the same step: `gh-store-media.c:332`, `:416`, `:445`; `gh-message-policy.c:464`; `gh_store_outbox_list_unfinished` (`gh-store.c:3817-3821`); and the `GhStoreBackend` enum itself (`gh-store.h:293-297`).
- WI-8 also updates every use of the backend enum inside the already-extracted calls module, which shares the exact-build runtime.
- Extract the neutral new-group shell and poll widgets out of the NIP-29 group UI here, since `gh-group-ui.c` and `gh-poll-ui.c` are already being converted. WI-9 and WI-10 both need them and can then run in parallel.
- Keep the pin, read, order, visibility and history tests.
- Provider metadata replaces generic model tests for "is group", fallback title, request eligibility, remote history and capabilities. The built-in NIP-17 adapter keeps its existing self-chat and request privacy rules.
- Generalize the existing delegate seam. Do not replace the model or build a second admission pipeline.

**Window contributions.** `GhWindowContributions` is Groundhog's adapter of shared UI registration, with typed slots `ACCOUNT_PAGE`, `NEW_MESSAGE_ACTION`, `CONVERSATION_INFO`, `COMPOSER_ATTACHMENT`, `MESSAGE_DECORATION`, `CALL_ACTION`, `PREFERENCES_GROUP`.

- Each registration carries a local ID, an optional backend match, and a main-context widget or action factory. The host owns returned widgets and cleanup handles.
- Public factories receive a backend/room key and a snapshot, not a mutable `GhWindow` or feature internals. Bundled adapters use the same slots plus private typed hooks into existing views.
- Order ties break by module ID, then local ID.
- On disable: hide buttons and actions, close contributed pages, reset affected composers, and rebind the selected room, all before releasing services.

**Extraction boundaries and degraded behaviour.**

1. **Calls (first).** The existing `calls_init`, `groundhog-calls`, `groundhog-call-ui` and `groundhog-call-runtime` already form a service/runtime/UI unit that does not require rewriting conversation persistence. Move signalling, runtime, actions and call-only UI into the `groundhog-calls` module. The core notifier consumes a typed call-notification projection rather than `GhCallService`. Keep the existing capability probe, Tor/network restrictions and no-ring policy; do not advertise calling without a working media factory. On disable: stop ringing and capture, close the call page, and terminate the session through the existing service shutdown. A live call is not resumed on re-enable.
2. **NIP-29.** Move the group service, outbox, group list and UI into `groundhog-nip29`. Encrypted transaction adapters stay in the private store runtime. Preserve relay/group identity, authorization, EOSE and cursor semantics, and queued operations. Provide a narrow same-build managed-room extension for Buzz.
3. **Buzz.** Ship `groundhog-buzz` separately with a required dependency on `groundhog-nip29`; separate Buzz service, UI and media sources from `GROUNDHOG_NIP29_SERVICE_SOURCES`. Move workspace discovery, admission, presence and typing, search, edits, forums and read-sync routing into the module. Managed-room storage stays under NIP-29 identity, using the persisted workspace and managed-room associations that the existing restore path uses; never infer authorization from a room ID. Fence managed rooms **before** ordinary NIP-29 restore and subscription. Without Buzz, or without fresh workspace authority, show a locked placeholder for managed rooms: no text, previews, search hits, queued publication, or legacy group fallback. During implementation, audit the exact persisted join between workspace and room using v16 fixtures. If the evidence cannot classify a room safely, **quarantine it** rather than treating it as ordinary NIP-29.
4. **MLS.** Move the service, provisioning, invitations, group UI and MLS-specific send/history/poll hooks into `groundhog-mls`. It must not depend on the NIP-29 module merely to reach the shared new-group shell or poll widgets; extract those neutral widgets where needed. Install and remove the inbox Welcome sink with the account runtime. On disable: stop KeyPackage and group activity **without** deleting state, marking Welcomes as handled, or issuing unsolicited withdrawals. Verify on re-enable that the existing inbox replay path can reconsider unhandled Welcomes. Pending commits, ratchets and sealed outbox items stay in their existing transactions. No crypto or wire behaviour changes.
5. **Media.** Move attachment clients and workflows, voice capture and playback, and web-media loaders into `groundhog-media`. Kind-15 parsing, harmless file placeholders, and encrypted cache and retention policy stay in core. The attachment slot offers select/prepare/send and fetch/open/save under existing consent, network routing and cancellation. MLS-specific attachment and epoch behaviour stays with MLS and consumes media as an optional provider. Buzz keeps its own media authorization and uses shared media facilities optionally. Without media: file and voice placeholders only, with no automatic retrieval, remote preview, or capture controls, and no implicit plaintext or direct-network fallback.

**Left on current paths in this delivery:** badges, draft sync, social lists, reports and public notes. Only their optional references to extracted providers move (for example attachments in issue reports). The core notifier, background reception and the NIP-17 outbox stay in core permanently within this plan's boundary.

**Out of scope:** out-of-process plugins, live binary replacement, and non-C loaders. Each would be a separate design.

### 5.7 Groundhog persistence and preferences

**Schema v17.**

- Replace `conversations.backend INTEGER NOT NULL CHECK (...)` with canonical `backend_id TEXT NOT NULL` (no default) and `UNIQUE (backend_id, backend_key)`.
- **Drop `outbox.backend`.** It is pure denormalization: no CHECK, no index, always copied from the row's conversation. Remove it with `ALTER TABLE outbox DROP COLUMN backend` and join `conversations` in `gh_store_outbox_list_unfinished` and the resume read. This removes the outbox rebuild and any per-code-path agreement rule. `DROP COLUMN` needs SQLite 3.35 or later inside every shipped SQLCipher; WI-0 confirms that per channel. Fallback if any channel is older: rebuild `outbox` with `backend_id` and enforce agreement in the schema through a composite foreign key to `UNIQUE (id, backend_id)` on `conversations`, never per code path.
- Mapping: `1 → org.nostr.groundhog.nip17`, `2 → org.nostr.groundhog.nip29`, `3 → org.nostr.groundhog.mls`.
- ID grammar: case-sensitive, lowercase reverse-DNS; ASCII; at least two nonempty dot-separated labels; each label starts with a letter, then letters, digits or hyphens; at most 128 bytes. The `org.nostr.groundhog.*` namespace is reserved for core and bundled providers. A third-party backend ID must fall under its module's reverse-DNS ID.
- Keep all `backend_key` bytes, row IDs, foreign-key links, message identifiers, read state, outbox bytes, and the persisted `room_id` values in the reaction tables. Do not add a Buzz numeric value or duplicate its conversations.
- **Never coerce unknown codes to NIP-17.** A `conversations.backend` value outside `1..3` fails the migration.

**Migration procedure.**

- Append v17; do not edit released migration text.
- **The runner must change.** The v17 step cannot be a plain entry in today's runner, because foreign keys are already on and the pragma is ignored inside the transaction. Extend `GhStoreMigration` with a code variant or pre- and post-transaction hooks, keeping `G_STATIC_ASSERT(G_N_ELEMENTS(migrations) == GH_STORE_SCHEMA_VERSION)`.
- Order: switch foreign keys off on the exclusive opening connection **outside** the transaction; begin; drop the triggers that reference `conversations` from `messages` (`messages_admit_seq`, `messages_keep_read_marker`, `messages_buzz_cleanup`); copy and validate; drop and rename; recreate the table's own indexes (including `conversations_by_backend_key`) and those triggers; run `foreign_key_check`; write `schema_migrations` and `user_version` in the same transaction; commit; then always restore foreign keys and re-run the existing read-back before the connection is handed off.
- Inventory the **actual v16 SQL from fixtures**, not just the v1 declarations, so every index, trigger and dependent object is accounted for.
- Test the migration against the SQLite version inside each channel's SQLCipher: `ALTER TABLE ... RENAME` re-validates the whole schema, and a trigger left referencing a dropped table makes it fail.
- No plugin code executes during store open.
- Roll back on inconsistent mapping, failed copy, foreign-key violation or disk failure. `store_migrate` is not cancellable today and v17 does not make it so. Preserve the existing encrypted database; no reset and no plaintext fallback. Test interruption at the existing store crash-test seams.

**Ownership.** Core owns all historical schema, including the NIP-29, MLS, Marmot and Buzz tables, indexes and cleanup triggers, whether or not their plugin is present. Those transactional helpers remain for bundled providers, and future changes to those tables are core migrations.

**Third-party persistence** uses two core-owned v17 tables in the encrypted per-account database:

- `plugin_schema(plugin_id TEXT PRIMARY KEY, version INTEGER NOT NULL)`; a missing row means version `0`.
- `plugin_data(plugin_id TEXT NOT NULL, key TEXT NOT NULL, value BLOB NOT NULL, PRIMARY KEY(plugin_id, key))`.
- Keys: nonempty UTF-8, no control characters, at most 255 bytes. Values: at most `GH_STORE_MAX_VALUE_SIZE`.
- No plugin DDL and no arbitrary SQL.
- A provider may supply ordered `from → from+1` data migrations that run before account start. They are declarative and namespace-local: `RENAME_KEY`, `REMOVE_KEY`, `PUT_DEFAULT`. A missing source is a no-op; a rename collision fails; defaults never overwrite.
- Core validates ownership, bounds and the full chain, then runs it and advances the version in one transaction.
- Failure, or stored data newer than the provider understands, blocks **that provider for that account** without blocking core or touching another namespace.
- Disabling or uninstalling does not drop data. Account forget still removes all account data through core.

**Absent or disabled backend.**

- A valid but unknown or unavailable backend keeps its encrypted rows.
- The UI shows a neutral unavailable-room projection: no message body, preview or cached sender data, and no automatic queries or publication. Core retention and explicitly confirmed local deletion still work.
- Outbox rows of a bundled backend stay pending but unscheduled; they are neither delivered nor dropped. (Public providers have no outbox rows in `@1`.)
- A locked store never opens or projects decrypted content.
- Re-enable restores through the current privacy and admission rules, then resumes durable work. There is no fallback send through another protocol.
- The existing NIP-17 fallback for **new** DM creation remains only where the current flow already allows it and the user sees the chosen protocol. The saved `default-dm-protocol` is never changed out from under the user.

**Feature availability.**

- `gh-features.h` stays the reviewed inventory of preference-controlled features, and gains provider IDs for the extracted features.
- `gh_features_for_preferences(void)` becomes `gh_features_for_preferences(const GhFeatureAvailability *availability)`; app services and `tests/ui/test_preferences.c` supply the snapshot.
- CMake generates the packaged-provider inventory from the actual module targets and dependency gates.
- `GhPluginHost` computes availability from **registered operations and current prerequisites**, not from descriptor claims: module present and active, service operation installed, plus the account, storage, media or network prerequisites for the particular control. Distinguish app configuration that can be edited while signed out from operations that need an active account.
- On snapshot change, notify the shell, update open Preferences bindings and actions, and detach provider callbacks before widget or module teardown.
- A feature that becomes unavailable keeps its preference value. Gated rows are unbound and insensitive with an honest reason; actions disappear or disable. An absent provider must not reset consent.

**Schema and privacy checks.**

- Keep the single Groundhog schema and every existing key, type and default. Extend the exact allowlist only for the three plugin keys.
- In `check_privacy.py`, require each runtime-gated preference to map to a declared provider and to have a real source consumer unless explicitly reserved. A build-side test inspects the generated inventory; it supplements the static check and does not replace it.
- Feature sources stay under the existing `src/` subtrees, with networking and TLS code inside the currently reviewed boundaries. Module registration and adapter translation units go under `src/plugins/<module>/`, because `check_privacy.py` scans only `src/` (plus `data/ui` and `data/agents`); a top-level `plugins/` directory would escape every rule. Add a self-test that the scan covers `src/plugins/`. Do not broaden privacy exemptions for modules, and do not weaken the GTK/libadwaita floor.
- Runtime tests cover: provider not built, built but absent, present but inactive, active, and stopped while Preferences is open.

### 5.8 Management UI and distribution

**UI.**

- Gnostr: reuse the existing manager panel and row, extended with trust and status.
- Groundhog: add a **Plugins** page reachable without an account, plus a narrow-layout details page reached by row activation. Follow the app's existing navigation and libadwaita patterns: a list with label and description, a switch for enablement, and details for version, origin, requirements and errors.
- Use text, not icon or colour alone, for "Bundled", "User-installed", "Needs approval", "Unavailable" and "Restart required".
- External trust uses a confirmation dialog that names the module and the requested access, with Cancel as the safe default. It says explicitly that native code can access the app's data beyond the displayed capabilities.
- Dependency, activation and trust errors stay available on the row and details page, not only in a toast.
- Preserve keyboard focus after the dialog closes, give switches accessible names, and keep everything navigable without a pointer.
- Share and Seal get equivalent minimal management surfaces; they do not need Groundhog's feature preferences.

**Build helper.** `cmake/NostrcPlugin.cmake`:

- adds the common `MODULE` target, generates or copies descriptors from one template, adds build and install rules and tests, and links the SDK explicitly;
- applies `nostrc_module_visibility(target SYMBOLS peas_register_types)` with `G_MODULE_EXPORT`; keeps `nostrc_library_visibility` for the SDK and support DSOs;
- uses ELF no-undefined and eager-load checks and normal Mach-O two-level linkage, and removes Gnostr's `-undefined dynamic_lookup`;
- preserves per-module compile definitions, resources and optional dependencies;
- for libraries currently supplied by executables, either moves the specific plugin-facing operation behind a service adapter or links the dependency as a real shared runtime with an explicit owner. Process-owned registries are never statically embedded in modules;
- fails configure or link when a required closure is unavailable.

**Packaging.**

- Native deb, RPM, Arch, Nix and source packages install bundled module leaves and runtime DSOs in standard or bundle-relative paths. Runtime and SDK payloads are separate wherever packages already split development files.
- Flatpak: add app-specific extension points with subdirectories mounted under the packaged-extension root (section 5.3), extension branch `1`. Do not expose the host home directory to find modules. Use app-local SDK/runtime copies **or** the same declared runtime dependency, never both with different SONAMEs.
- macOS: app-shipped modules go in the bundle's plug-ins directory, with DSO dependencies in its library/framework directory and `@loader_path` / `@rpath` paths. External binaries must satisfy the actual signing and library-validation policy. Validate signed-bundle loading on a supported macOS package route before declaring third-party support there. If a shipping channel forbids external native libraries, that is a release blocker for that channel, not a reason to disable platform protections silently.

## 6. File-by-file impact

Paths marked "new" do not exist. Where a row names a bounded set rather than exact files, resolve the owners from the real target and source lists before editing; do not invent packaging or source filenames.

| File or bounded file set | Change and dependency |
|---|---|
| Root `CMakeLists.txt`; new `nostr-plugin/CMakeLists.txt`, `nostr-plugin-1.0.pc.in`, `NostrPluginConfig.cmake.in` | Build the SDK before hosting apps; install version and exports; register headless and installed-SDK tests. Host-enabled builds require the SDK; unrelated library-only builds do not acquire libpeas. |
| New `nostr-plugin/include/nostr-plugin-1.0/nostr-plugin{,-info,-context,-relay,-event-store,-signer,-data,-ui,-host}.h` and matching `nostr-plugin/src/` units | Own the ABI types, validation, broker, lifetime, descriptor/catalogue and engine logic of sections 5.2-5.4. Add `nostr-plugin/tests/` fixtures and an installed-SDK consumer. |
| New `cmake/NostrcPlugin.cmake`, `cmake/NostrcPluginDescriptor.plugin.in` | Common module target and descriptor generation. Reuse `cmake/NostrcVisibility.cmake` unchanged unless its libpeas-entry export check demonstrably needs a portability correction. |
| `apps/gnostr/CMakeLists.txt`, `src/main_app.c`, `src/util/gnostr-plugin-manager.{c,h}` | Replace plugin build and host setup, startup and test entry (`--test-plugin-load`, add `--safe-mode`), account and window forwarding, enablement and shutdown. New `src/util/gnostr-plugin-services.{c,h}` and a private extension header implement the adapters. Delete `src/gnostr-plugin-api.{c,h}` in the same cutover. |
| `apps/gnostr/src/ui/gnostr-session-view.{c,h}`, `gnostr-plugin-manager-panel.c`, the plugin manager and row Blueprints, `apps/gnostr/data/schemas/org.gnostr.gnostr.gschema.xml` | Update panel and widget types; trigger host transitions; show trust and status; add the `trusted-plugins` key. Run a repository-wide symbol search for remaining direct API callers before removing the old API. |
| `apps/gnostr/plugins/{communikeys-communities,concord-communities,mls-groups,nip17-dms,nip29-groups,nip34-git,nip47-nwc,nip49-keyencrypt,nip55-androidsigner,nip57-zaps,nip64-chess,nip77-negentropy,nip98-httpauth,nip99-marketplace}/` | For **each** directory: update `CMakeLists.txt`, descriptor metadata, the registration translation unit, and helper, header and test files that reference the old API. Keep IDs and local tests. Preserve the conditional NIP targets. Include `nip47-nwc` in the migration and in all-14 test builds without making it default-enabled. |
| `apps/gnostr/tests/plugin_api_app_stubs.c`, `test_plugin_raw_relay_api.c`, `test_plugin_publish_ack.c` | Replace the stub linkage with focused adapter test providers; port both tests to the new production adapter. |
| `gnome/groundhog/src/main.c`, `src/app/gh-app-services.{c,h}`, new `src/app/gh-plugin-host.{c,h}` | Add startup, quiesce and window hooks and `--safe-mode`; remove direct feature ownership and attachments at each cutover. Remove the borrowed calls, Buzz and MLS getters (`gh-app-services.h:53-65`) from production paths; test-only control uses a typed active-provider lookup and stays unreachable from shipping builds. |
| Groundhog `src/app/gh-account-store.*`, `gh-app-outbox.*`, `gh-account-ui.*`, `gh-send-ui.*`, `gh-new-message-*`, `gh-dm-inbox.*`, `gh-notifier.*`, `src/ui/gh-preferences-dialog.*`, and the conversation info, list, view and menu files | Introduce the pre-close barrier, provider dispatch, scoped hooks and runtime gates. Move feature-specific wiring to module adapters, leaving generic widget and render infrastructure. Use the enum and direct feature-symbol inventory from section 4.2; update every call, SQL binding, template and property binding, and test in the corresponding cutover. |
| Groundhog `src/app/gh-conversation.{c,h}`, `gh-conversation-private.h`, `gh-conversation-store.{c,h}`, `gh-message.*`; new `gh-backend-registry.*`; new Groundhog contract header and implementation | Replace identity and the fixed delegate slots; add the provider, rooms and admission contracts. Where signatures change, land property, constructor, lookup, admission and restore callers atomically. |
| Groundhog `src/store/gh-store-schema.c`, `gh-store.h`, `gh-store.c` (`store_migrate`, `store_configure`, outbox SQL), `gh-store-conversations.*`, `gh-store-reactions.c`, `gh-store-media.c`, the NIP-29, MLS, Marmot and Buzz store files, `src/app/gh-message-policy.c`, and all affected outbox, search and maintenance SQL | Append v17; extend the migration runner with pre/post-transaction hooks; move numeric translation into the migration; replace `GhStoreBackend` and the SQL literals; generalize the room-key expression; add the core plugin-data coordinator; keep existing store transaction helpers. `gh-store-key.h` and the key provider contracts are unchanged. |
| Groundhog `CMakeLists.txt`; new `src/plugins/{calls,nip29,buzz,mls,media}/`, each with `CMakeLists.txt`, descriptor, and a registration/adapter translation unit | Define the module cohorts and the shared private runtime; remove direct app feature linkage as each slice lands. Existing feature sources stay in place unless moving them is necessary for target separation. Keep the `cmake/GroundhogCalls.cmake` backend probes and feed their results to the call module inventory. |
| Groundhog `src/app/gh-features.h`, `data/org.nostr.Groundhog.gschema.xml`, new plugin management UI and Blueprint with resource registration, `tests/check_privacy.py`, `tests/ui/test_preferences.c` | Add availability and trust UI; preserve the static privacy and self-tests and add runtime coverage. Wire app integration tests and LSan module paths into Groundhog's CMake. |
| `gnome/nostr-share/CMakeLists.txt`, `gnome/nostr-seal/CMakeLists.txt`, and each app's startup, settings and management entry points | Add the common host. Exact startup and schema filenames must be resolved from the real executable targets (`nostr-share`; `nostr-seal` and `nostr-seal-gtk`) and their app IDs; verify explicit enablement in each. Do not expand the SDK to accommodate app-specific behaviour. |
| Flatpak directories (`gnome/groundhog/packaging/flatpak`, `apps/gnostr/flatpak`, `packaging/flatpak`); `flake.nix`; `packaging/archlinux/groundhog/PKGBUILD`; `packaging/rpm/groundhog.spec`; `packaging/debian-desktop/changelog`; Groundhog metainfo; analogous app install manifests and macOS packaging owners | Add runtime and module payloads and extension paths; verify staged and native install and dependency resolution. Exact Flatpak manifest filenames and macOS packaging targets need inspection. |
| `VERSION_MANIFEST.md`, `docs/plans/README.md`, this plan; new `nostr-plugin/README.md` | Record the version decisions in section 7, the SDK authoring and trust contract, and the plan index entry. No `AGENTS.md` rule changes. |

## 7. Version decisions, rollback and risks

**Version decisions** (per `AGENTS.md` component versioning; do not change Latest release or Release tag before publication):

| Component | Decision |
|---|---|
| `nostr-plugin` (new) | `1.0.0`, `Unreleased`, tag `—`. `nostr-plugin/CMakeLists.txt` is the authority for generated version, ABI and package metadata. |
| gnostr | **0.2.1 → 0.3.0** with the API cutover (breaking plugin surface on a `0.x` component). |
| groundhog | **0.14.0 → 0.15.0** with its first shipped host and plugin functionality; release notes call out schema v17 when it lands in that unreleased wave. Update every authoritative CMake and package source listed in the manifest (`VERSION_MANIFEST.md:418`) in the same commit as the decision. |
| nostr-gobject | **3.1.1 unchanged.** No library API, dependency, build-contract or shipped-artifact change. Do not touch its CMake or Meson version declarations. |
| nostr-gtk | **2.0.2 unchanged**, same reasoning. |
| marmot-gobject and the underlying NIP libraries | Unchanged. |
| nostr-share | **0.1.0 → 0.2.0** (new app capability), authority `gnome/nostr-share/CMakeLists.txt` (`NOSTR_SHARE_VERSION`). |
| nostr-seal | **0.1.3 → 0.2.0** (new app capability), authority `gnome/nostr-seal/src/main.c` (`NOSTR_SEAL_VERSION`). The nsealed format version is unaffected. |

**Gnostr rollback.** Old binaries cannot load the new ABI, and new binaries cannot load the old one. Distinct install roots (`.../plugins/1/` versus the old `share/gnostr/plugins`) prevent accidental loading across upgrades. GSettings enabled IDs and plugin data remain usable on rollback with the matching modules. Document recompilation and porting for third-party authors. Reinstalled external binaries are never auto-enabled without approval.

**Groundhog rollback.** Until v17, the old encrypted schema stays readable. After v17, v16 binaries refuse with `GH_STORE_ERROR_NEWER_SCHEMA`. There is no downgrade migration: rollback requires restoring a matching pre-upgrade encrypted backup and its key custody, with the effective loss of later changes unless separately exported through existing supported paths. Plugin disablement is **not** a schema downgrade.

**Primary implementation risks**, each gated by a named test in section 9:

1. The bundled support DSO accidentally duplicates GTypes, relay globals or SQLite. Gate: link-map and export checks in WI-6.
2. Moving the lifecycle too late lets callbacks keep an old store alive or write into a new epoch. Gate: the pre-close barrier lands in WI-5; account-switch tests in WI-6 (while ringing), WI-8 and WI-12.
3. Losing Buzz classification lets a managed room fall through to ordinary NIP-29. Gate: missing-provider tests in WI-9.

## 8. Execution index

Sizes: S (under a day), M (days), L (about a week), XL (multi-week). Each item leaves both apps shippable. No phase may ship two active implementations of one feature.

| ID | Goal | Done when | Key files | Depends on | Size |
|---|---|---|---|---|---|
| WI-0 | Tracker entry and frozen inventory | Bead filed and claimed (after `bd search` confirms no keeper); `docs/plans/README.md` row added; live API symbols, host targets, packaging entry points, enum/SQL consumers and v16 schema objects enumerated; event-dispatch finding re-confirmed including indirect registrations; old ELF imports inspected | `docs/plans/README.md`, this plan | none | S |
| WI-1 | `nostr-plugin` SDK and host runtime | Library builds and installs with the names in 5.1; all SDK unit tests in 9.2 pass; no app behaviour changed | `nostr-plugin/**`, root `CMakeLists.txt`, `VERSION_MANIFEST.md` | WI-0 | L |
| WI-2 | Module build helper, fixtures, installed-SDK consumer | `cmake/NostrcPlugin.cmake` builds a fixture module solely against the staged installed SDK; export, runtime-dependency and undefined-import checks pass on ELF and Mach-O | `cmake/NostrcPlugin.cmake`, `cmake/NostrcPluginDescriptor.plugin.in`, `nostr-plugin/tests/` | WI-1 | M |
| WI-3 | Gnostr service adapters, landed unused | Adapters for relay, event store, signer, data, UI host and the three `gnostr/*` contracts exist with tests; callers of the five synchronous calls (`query_events`, `get_event_by_id`, `load_data`, `store_data`, `delete_data`) converted to async over a temporary plugin-local wrapper; old API still in use | `apps/gnostr/src/util/gnostr-plugin-services.{c,h}`, plugin sources | WI-1 | L |
| WI-4 | Gnostr atomic cutover | Manager, session UI and all 14 modules on the shared interface; `gnostr-plugin-api.{c,h}` and the WI-3 temporary wrapper deleted; `--safe-mode` works; `gnostr-plugin-load` passes with an explicit 14-module expectation; gnostr at 0.3.0 | `apps/gnostr/**` rows in section 6 | WI-2, WI-3 | XL |
| WI-5 | Groundhog host, management UI, safe mode | `GhPluginHost` in the service table; Plugins page; three settings keys; `--safe-mode`; `GhAccountStore` pre-close barrier, generation/epoch checks and account-runtime records in place; the WI-2 fixture module loads in Groundhog; store still v16; groundhog at 0.15.0 | `src/app/gh-plugin-host.{c,h}`, `gh-app-services.*`, `gh-account-store.*`, `main.c`, gschema, new UI | WI-2 | L |
| WI-6 | Calls extraction and private runtime DSO | `groundhog-calls` module ships; `groundhog-feature-runtime` exists with verified single ownership of SQLCipher, GTypes and session state; notifier uses the call projection; feature-availability snapshot wired; account switch while ringing tested | `src/plugins/calls/`, `gh-call-*`, `gh-features.h`, `gh-notifier.*`, `CMakeLists.txt` | WI-5 | XL |
| WI-7 | Share and Seal host integration (subject to open question 2) | Each app discovers, gates on consent, and loads a user fixture plugin through its real entry point; `--safe-mode` works in each; versions bumped | `gnome/nostr-share/**`, `gnome/nostr-seal/**` | WI-2 | M |
| WI-8 | Backend registry, public contract and schema v17, landed atomically | `backend-id` replaces the enum across all 24 files, the store's `GhStoreBackend`, the SQL literals and the calls module; migration runner extended; v17 migration tests pass; neutral new-group and poll widgets extracted; a fixture backend built only against the installed `Groundhog::PluginContract` passes; existing bundled services run behind in-process adapters | `gh-conversation*`, `gh-backend-registry.*`, `src/store/**`, `gh-app-outbox.*`, `gh-group-ui.*`, `gh-poll-ui.*` | WI-5 (scheduled after WI-6 to avoid conflicting edits in `CMakeLists.txt` and `gh-conversation*`; not a blocking edge) | XL |
| WI-9 | NIP-29 and Buzz extraction, together at the managed-room boundary | `groundhog-nip29` and `groundhog-buzz` modules ship; NIP-29 works with Buzz absent; managed rooms show locked placeholders without Buzz; private provider registry carries the managed-room extension | `src/plugins/nip29/`, `src/plugins/buzz/`, `src/nip29`, `src/buzz`, `gh-group-ui`, `gh-buzz-ui` | WI-6, WI-8 | XL |
| WI-10 | MLS extraction | `groundhog-mls` ships independent of NIP-29; Welcome sink follows the account runtime; pending-commit restart tests pass | `src/plugins/mls/`, `src/mls`, `gh-mls-ui`, `gh-dm-inbox.*` | WI-6, WI-8 (parallel with WI-9) | L |
| WI-11 | Media extraction | `groundhog-media` ships; conversation modules function without it; placeholders shown when absent; MLS and Buzz bind to it late through the private provider registry | `src/plugins/media/`, `src/media`, `gh-attachment-ui.*` | WI-9, WI-10 | L |
| WI-12 | Packaging and final lifecycle verification | Packages on every channel carry modules and runtime DSOs; the **same fixture binary** loads in Gnostr and Groundhog; LSan cycle tests pass with no Groundhog suppressions | packaging rows in section 6 | WI-4, WI-11, and WI-7 if it is kept | L |
| WI-13 | Manual installed-route verification | Checklist in 9.8 executed and recorded per route, with skipped and owner-only checks listed separately | none (verification) | WI-12 | M |

## 9. Implementation order and verification

### 9.1 WI-0: tracker and inventory

Search active and closed Beads for a keeper (none found at planning time). Create and claim a primary task only if still absent; use child tasks for independently landable slices with real blocking edges only. Add this plan to `docs/plans/README.md` as `plan-only`, primary bead `— (not yet filed)`, shipped commits `—`; fill in the real ID after creation and update status as code lands.

At implementation start, enumerate:

- live `gnostr_plugin_context_*` symbols and every host UI call (the section 5.2 freeze gate);
- host app targets and packaging entry points;
- enum consumers (the 24 files), the store's `GhStoreBackend` users, and the numeric SQL literals and persisted `room_id` columns listed in section 4.2;
- every v16 schema object, from fixtures;
- the SQLite version inside each channel's SQLCipher (decides `DROP COLUMN` versus the outbox rebuild fallback in section 5.7);
- the lowest libpeas-2 version on target distributions (open question 3).

Re-verify the event-dispatch finding, including indirect registrations, and inspect the ELF imports of the existing modules. Repairing old ELF behaviour is not a prerequisite for replacing it.

### 9.2 WI-1 and WI-2: SDK, helper and fixtures

Lands without changing app behaviour. Tests:

- compiled version checks;
- missing, malformed and unsupported ABI key and loader;
- required and optional capabilities, including unknown IDs;
- duplicates in every origin class;
- dependency order and cycles;
- consent replacement (changed fingerprint);
- activation failure rollback;
- callback and destroy-notify ordering;
- an old compiled fixture against a newer compatible runtime.

Fixtures carry a **registration marker** to prove that blocked modules never enter native registration. Build one fixture solely against the staged installed SDK, and check exact module exports, runtime dependencies and undefined imports on ELF and Mach-O. Load new modules under eager binding rather than inferring success from a link.

### 9.3 WI-3 and WI-4: Gnostr

Adapter preparation can land unused and tested. Then switch the manager, the app and session UI, and **all 14** modules, and remove the old API, together.

- Run `gnostr-plugin-load` through `--test-plugin-load` in the real app with all three conditional NIP dependencies available, requiring an explicit 14-module expectation. Also test the optional-dependency-off build.
- Port and run `gnostr-test-plugin-raw-relay-api` and `gnostr-test-plugin-publish-ack`, including negative ACK and cancellation.
- Against real entry points, verify: Gnostr data location unchanged; the settings widget uses the active instance; sidebar and panel removal; re-enable; `--safe-mode` starts with no module registered and leaves settings untouched.
- Confirm the WI-3 temporary async wrapper is gone and no `gnostr_plugin_context_*` symbol remains in the tree.

### 9.4 WI-5, WI-6, WI-7: Groundhog host, calls, Share/Seal

Groundhog stays on v16 here, and all other features work as before.

- Prove that the WI-2 fixture module loads into Groundhog, receives Groundhog's host ID and a nullable account, and has no app-symbol imports. The cross-host proof (the same binary in Gnostr and Groundhog) belongs to WI-12, because Gnostr cannot load an SDK module before WI-4 and the Groundhog track must not wait on it.
- Exercise real windowless startup, a later window, safe-mode recovery, missing media prerequisites, notification policy, disabling calls while ringing, and switching account while ringing.
- Test the pre-close barrier directly: an in-flight operation borrowed from the old store drains before the store closes, and a late completion from the old epoch cannot mutate the new model.
- Add real-entry smoke tests for user-plugin consent and loading in Share and Seal.

### 9.5 WI-8: backend abstraction and v17

Lands atomically. Existing bundled service implementations run behind in-process adapters until their module cutovers. Tests:

- fresh v17;
- encrypted v16 upgrade with all three backend values and Buzz managed records;
- interruption and rollback;
- plugin-data migration errors and newer-version data;
- v16 binary refusal;
- the same local room ID under two providers, including one fixture provider, with distinct derived room keys in the reaction tables;
- a `conversations.backend` value outside `1..3` fails the migration and leaves the v16 database intact;
- foreign-key enforcement is on, and verified, on the connection handed off after v17;
- the fixture backend built against the installed `Groundhog::PluginContract`: room projection, each admission result, attempt-and-report send, absent-provider display, re-enable;
- admission, visibility, order and dedup invariants;
- old durable rows with an absent provider, a retained pending send, and intact restoration after reactivation.

### 9.6 WI-9, WI-10, WI-11: extractions

Order: NIP-29 with Buzz (WI-9) and MLS (WI-10) can proceed in parallel once WI-8 has extracted the neutral widgets; media (WI-11) follows both. The app is shippable after each merge.

- Run the affected local-relay service and UI tests, the MLS Welcome and pending-commit restart tests, and the attachment, voice and Blossom privacy and media tests.
- Changes at relay interfaces preserve event-driven delivery. Run the `nostr-protocol-smells` skill or the `nostr-protocol-review` workflow before merging them, as `AGENTS.md` requires.
- Test NIP-29 loaded with Buzz absent, MLS independent of NIP-29, and all conversation modules functioning without media.
- Test the private provider registry: media activated after MLS binds late; media stopped first leaves MLS running with `CLOSED` from the stale reference; Buzz cannot activate without NIP-29.

### 9.7 WI-12: packages and lifecycle

Commands:

```bash
scripts/test-gate.sh --base "$BASE" --head "$HEAD_SHA" --explain   # plan only
scripts/test-gate.sh --base "$BASE" --head "$HEAD_SHA"             # execute affected checks
cmake --build <build-dir>
ctest --test-dir <build-dir> --output-on-failure \
  -R 'gnostr-plugin-load|gnostr-test-plugin-(raw-relay-api|publish-ack)|groundhog-privacy-static|groundhog-gtk-lsan'
```

Also run the registered preference, migration and plugin integration tests. Use isolated XDG and GSettings and a private bus and signing fixture. Under Groundhog's Linux LSan route, repeat: disable/enable; account switch during in-flight operations; store reopen of the same account; window and settings close; shutdown. No Groundhog leak suppressions. On macOS use the repository's Secret Service test configuration (`-DNIP55L_SECRET_BACKEND=libsecret`, `-DGROUNDHOG_STORE_KEY_DEFAULT_BACKEND=secret-service`), never the developer keychain.

### 9.8 WI-13: manual installed-route checks

Routes: a staged native Linux install, the macOS bundle with development paths unset, and the Flatpak app with both a sandbox user install and a mounted extension. In each:

1. Discover an external fixture without executing it.
2. Approve and enable it.
3. Restart and verify persisted intent.
4. Replace the binary and verify the reapproval or restart requirement.
5. Disable and revoke.
6. Recover with `--safe-mode`.
7. Check duplicate diagnostics and the missing-module UI.
8. Verify a disabled module cannot send or fetch.
9. Verify an unavailable Groundhog conversation is still present after the module is reinstalled.

Record actual executions, skipped capabilities, and owner-only installed-channel checks separately.

## 10. Open questions

1. **Should Gnostr's app-specific contracts be public?** `gnostr/navigation@1`, `gnostr/repository-browser@1` and `gnostr/relay-ingest@1` are private to the bundled cohort in this plan. A third-party Gnostr plugin therefore cannot open a profile or thread, or add to the repository browser. Publishing them means freezing three more interfaces in an installed `Gnostr::PluginContract`, mirroring Groundhog. This changes WI-3's scope and gnostr's ABI commitment.
2. **Should Share and Seal host plugins in this delivery?** The decision was "all apps", and the design supports them. But `nostr-share` is a one-shot CLI and dialog, and `nostr-seal` advertises never holding the user's nsec; in-process third-party code in either widens their trust boundary for little evident benefit. WI-7 is isolated so it can be dropped or deferred without affecting any other item.
3. **libpeas version floor.** Gnostr declares none today. No API in this design is known to need more than 2.0, but the minimum must be confirmed against the lowest libpeas-2 shipped by the target distributions before `nostr-plugin` declares one.
4. **Buzz managed-room classification.** If the v16 fixtures do not establish a safe join between workspace and room, the plan quarantines the room. Whether any real stores contain such rooms is unknown until WI-9's audit.
5. **Should modules be able to publish services to other modules through the public SDK?** This plan keeps that out of the 1.0 ABI and gives Groundhog's bundled cohort a private registry, so a third-party module can never extend another module. Putting it in the ABI means designing and testing it in WI-1 before the freeze: provided-capability declarations, registration and revocation, and late binding.
6. **Should third-party Groundhog backends get a durable outbox?** This plan says no for `groundhog/backend@1`: their sends are attempt-and-report and nothing is queued across restarts. Saying yes adds a core outbox service (enqueue an opaque bounded payload, report status) and a provider `deliver_async(op)` that core calls on start and retry, and it keeps a backend column on `outbox`.
7. **Reaction room keys.** This plan leaves persisted keys alone and prefixes only new backends. The alternative is to migrate all persisted keys to a backend-scoped form in v17, which is more uniform but widens the migration to the three reaction tables.

## 11. Corrections applied to the planning baseline

These record where this document deliberately differs from the `context_builder` draft or the first scaffold, so a corrected item does not read as a dropped one.

| Item | Draft said | Corrected to | Evidence |
|---|---|---|---|
| Delegate slots | `groups[2]` | `groups[N_GROUP_BACKENDS]` | `gnome/groundhog/src/app/gh-conversation-store.c:6`, `:32` |
| nostr-seal version | "next 0.x minor"; add a manifest row if missing | 0.1.3 → 0.2.0; the row exists | `VERSION_MANIFEST.md:450` |
| libpeas floor | `libpeas-2 >= 2.2` | No floor asserted; open question 3 | `apps/gnostr/CMakeLists.txt:57` has none; no 2.2-only API identified |
| `gh-app-services.h` surface | Scaffold: only `new` / `free` / `attach_window` | Also nine borrowed getters | `gnome/groundhog/src/app/gh-app-services.h:47-65` |
| `GnostrEventHandler` dispatch | Scaffold: unverified | Confirmed no callers tree-wide | section 4.1 |
| Seal/Share hosting | Stated as settled | Kept as WI-7, flagged as open question 2 | `gnome/nostr-share/README.md`, `gnome/nostr-seal/README.md` |
| Outbox encoding audit | "Map outbox encodings only after checking their enum and v16 fixture data" | Removed; the column is dropped instead | Every writer binds `GhStoreBackend` from the conversation (`gh-store.h:293-297`, `gh-store.c:3470`, `gh-store-nip29.c:460`) |
| Outbox `backend_id` plus per-path agreement checks | Replace the column and enforce agreement on every path | `DROP COLUMN` and join; composite-FK fallback | Critique finding 7; the column has no CHECK or index (`gh-store-schema.c:77`) |
| v17 as a plain migration step | FK off "before the transaction" | Runner gains pre/post-transaction hooks | `gh-store.c:1309`, `:1383-1418` |
| Cancellation as a v17 rollback trigger | Listed | Dropped | `store_migrate` takes no `GCancellable` (`gh-store.c:1383`) |
| Event-store query bound | "Bounded by host policy" only | Caller `limit` plus `truncated` flag | Critique finding 11; consistency with the relay query rule |
| Module directories | `gnome/groundhog/plugins/<module>/` | `gnome/groundhog/src/plugins/<module>/` | `tests/check_privacy.py` scans only `src/` |
| Cross-host fixture proof | In the Groundhog host step | Moved to WI-12 | Gnostr cannot load SDK modules before WI-4 |
| Work-item edges | WI-8 after WI-6; WI-9 and WI-10 after WI-8 | WI-8 needs WI-5; WI-9 and WI-10 need WI-6 and WI-8 | `gnome/groundhog/CMakeLists.txt:4205-4211` |
| Groundhog 0.15.0 bump | With calls | With WI-5 | WI-5 already ships the Plugins page, schema keys and `--safe-mode` |
| Inter-module services | Implied ("optional provider", "managed-room extension") | Specified as a private Groundhog registry | Critique finding 4 |
| Durable send for public providers | Unspecified | None in `@1`; open question 6 | Critique finding 9 |

## 12. References

- libpeas 2 documentation: https://gnome.pages.gitlab.gnome.org/libpeas/libpeas-2/
- libpeas 1 → 2 migration: https://gnome.pages.gitlab.gnome.org/libpeas/libpeas-2/migrating-1to2.html
- PeasEngine: https://gnome.pages.gitlab.gnome.org/libpeas/libpeas-2/class.Engine.html
- PeasObjectModule: https://gnome.pages.gitlab.gnome.org/libpeas/libpeas-2/class.ObjectModule.html
- PeasPluginInfo: https://gnome.pages.gitlab.gnome.org/libpeas/libpeas-2/class.PluginInfo.html
- GNOME Builder plugin docs (`X-Builder-ABI`): https://builder.readthedocs.io/plugins/creating.html
- Prior plans: `docs/plans/groundhog-gnome-messaging-2026-09-25.md`, `docs/plans/groundhog-cordn-support-2026-11-11.md`, `docs/plans/groundhog-buzz-relay-support-2026-12-07.md`, `docs/plans/nip-29-gnostr-plugin-2026-05-18.md`
- Repo rules: `AGENTS.md` (component versioning, testing, LSan, keychains, protocol review), `VERSION_MANIFEST.md`, `docs/TESTING.md`
