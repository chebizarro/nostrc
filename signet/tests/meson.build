# SPDX-License-Identifier: MIT
#
# Signet tests
#
# PARITY RULE (fp-52iq): this file and tests/CMakeLists.txt must build and run
# the same test set. CMake is the shipped build configuration, so a test that
# lives only here provides no assurance for releases. Add a test to BOTH lists,
# or record the reason for the omission next to it.

# fp-3126: assert() is compiled out under NDEBUG (which the CMake Release
# build defines), taking any side-effecting call inside it with it. Tests use
# CHECK() from test_check.h, but keep asserts live in test targets too so a
# file that forgets the header still gets working checks.
signet_test_c_args = ['-UNDEBUG']

test_signetctl_intent_exe = executable('test_signetctl_intent', 'test_signetctl_intent.c',
  link_with: signet_core, include_directories: signet_includes,
  dependencies: signet_deps + [in_tree_dep], c_args: signet_test_c_args, install: false)
test('signetctl_intent', test_signetctl_intent_exe)

test_secret_input_exe = executable('test_secret_input', 'test_secret_input.c',
  link_with: signet_core, include_directories: signet_includes,
  dependencies: signet_deps + [in_tree_dep], c_args: signet_test_c_args, install: false)
test_http_listen_exe = executable('test_http_listen', 'test_http_listen.c',
  link_with: signet_core, include_directories: signet_includes,
  dependencies: signet_deps + [in_tree_dep], c_args: signet_test_c_args, install: false)
test_bootstrap_security_exe = executable('test_bootstrap_security', 'test_bootstrap_security.c',
  link_with: signet_core, include_directories: signet_includes,
  dependencies: signet_deps + [in_tree_dep], c_args: signet_test_c_args, install: false)
test('bootstrap_security', test_bootstrap_security_exe)
test_challenge_transports_exe = executable('test_challenge_transports', 'test_challenge_transports.c',
  link_with: signet_core, include_directories: signet_includes,
  dependencies: signet_deps + [in_tree_dep], c_args: signet_test_c_args, install: false)
test('challenge_transports', test_challenge_transports_exe)
test_nip5l_wire_exe = executable('test_nip5l_wire', 'test_nip5l_wire.c',
  link_with: signet_core, include_directories: signet_includes,
  dependencies: signet_deps + [in_tree_dep], c_args: signet_test_c_args, install: false)
test('nip5l_wire', test_nip5l_wire_exe, timeout: 60)
test_nip5l_wipe_exe = executable('test_nip5l_wipe', 'test_nip5l_wire.c',
  '../src/nip5l_transport.c', '../src/secret_json.c',
  link_with: signet_core, include_directories: signet_includes,
  dependencies: signet_deps + [in_tree_dep],
  c_args: signet_test_c_args + ['-DSIGNET_ENABLE_TEST_HOOKS=1'], install: false)
test('nip5l_wipe', test_nip5l_wipe_exe, timeout: 60)
test_nip5l_line_cap_exe = executable('test_nip5l_line_cap', 'test_nip5l_line_cap.c',
  link_with: signet_core, include_directories: signet_includes,
  dependencies: signet_deps + [in_tree_dep], c_args: signet_test_c_args, install: false)
test('nip5l_line_cap', test_nip5l_line_cap_exe, timeout: 60)
test_http_routes_exe = executable('test_http_routes', 'test_http_routes.c',
  link_with: signet_core, include_directories: signet_includes,
  dependencies: signet_deps + [in_tree_dep], c_args: signet_test_c_args, install: false)
test('secret_input', test_secret_input_exe)
test('http_listen', test_http_listen_exe)
test('http_routes', test_http_routes_exe)
test_memory_hardening_exe = executable('test_memory_hardening', 'test_memory_hardening.c',
  link_with: signet_core, include_directories: signet_includes,
  dependencies: signet_deps + [in_tree_dep], c_args: signet_test_c_args, install: false)
test('memory_hardening', test_memory_hardening_exe)
test('memory_hardening_daemon', find_program('python3'),
  args: [files('test_memory_hardening_daemon.py'), signetd_exe], timeout: 30)
test('daemon_startup', find_program('sh'),
  args: [files('test_daemon_startup.sh'), signetd_exe, signetctl_exe], timeout: 120)
test_dbus_tcp_exe = executable('test_dbus_tcp', 'test_dbus_tcp.c',
  link_with: signet_core, include_directories: signet_includes,
  dependencies: signet_deps + [in_tree_dep], c_args: signet_test_c_args, install: false)
test('dbus_tcp_daemon', find_program('python3'),
  args: [files('test_dbus_tcp_daemon.py'), signetd_exe, test_dbus_tcp_exe], timeout: 120)
test('dbus_tcp_authorized', test_dbus_tcp_exe, timeout: 30)
# Stock daemon: exercise the production [uid_map] resolver, not the fixture override.
if not get_option('signet_enable_test_hooks')
  credential_grants_fixture = executable('credential_grants_fixture', 'credential_grants_fixture.c',
    link_with: signet_core, include_directories: signet_includes,
    dependencies: signet_deps + [in_tree_dep], c_args: signet_test_c_args, install: false)
  test('dbus_credential_grants', find_program('python3'),
    args: [files('test_dbus_credential_grants.py'), signetd_exe, credential_grants_fixture,
           session_curl_dep.found() ? '1' : '0'],
    timeout: 90)
  if get_option('signet_enable_passkeys')
    test('dbus_passkey_grants', find_program('python3'),
      args: [files('test_dbus_credential_grants.py'), signetd_exe, credential_grants_fixture, '--passkeys'],
      timeout: 90)
  endif
endif
# W3/W4 deployment packaging and explicitly enabled live drills (separate ownership).
nip46_reference_client = executable('nip46_reference_client',
  'integration/nip46_reference_client.c',
  link_with: signet_core, include_directories: signet_includes,
  dependencies: signet_deps + [in_tree_dep], install: false)
test('deployment_contract', find_program('bash'),
  args: [meson.current_source_dir() / 'test_deployment_smoke.sh', '--static'],
  depends: nip46_reference_client)
if get_option('signet_deployment_live_tests')
  test('production_roundtrip', find_program('bash'),
    args: [meson.current_source_dir() / 'integration/test_production_roundtrip.sh',
           nip46_reference_client.full_path()],
    depends: nip46_reference_client, suite: ['live', 'manual', 'deployment'], timeout: 600)
endif
# End W3/W4 block.

test_exe = executable('test_signet_smoke',
  'test_signet_smoke.c',
  link_with: signet_core,
  include_directories: signet_includes,
  dependencies: signet_deps + [in_tree_dep],
  c_args: signet_test_c_args,
  install: false,
)

test_health_readiness_exe = executable('test_health_readiness',
  'test_health_readiness.c',
  link_with: signet_core,
  include_directories: signet_includes,
  dependencies: signet_deps + [in_tree_dep],
  c_args: signet_test_c_args,
  install: false,
)

test_ssh_agent_wire = executable('test_ssh_agent_wire',
  'test_ssh_agent_wire.c',
  link_with: signet_core,
  include_directories: signet_includes,
  dependencies: signet_deps + [in_tree_dep],
  c_args: signet_test_c_args,
  install: false,
)

test_replay = executable('test_replay_cache',
  'test_replay_cache.c',
  link_with: signet_core,
  include_directories: signet_includes,
  dependencies: signet_deps + [in_tree_dep],
  c_args: signet_test_c_args,
  install: false,
)

test_replay_reload_race = executable('test_replay_reload_race',
  'test_replay_reload_race.c',
  link_with: signet_core,
  include_directories: signet_includes,
  dependencies: signet_deps + [in_tree_dep],
  c_args: signet_test_c_args,
  install: false,
)

test_policy = executable('test_policy_engine',
  'test_policy_engine.c',
  link_with: signet_core,
  include_directories: signet_includes,
  dependencies: signet_deps + [in_tree_dep],
  c_args: signet_test_c_args,
  install: false,
)

test_audit = executable('test_audit_logger',
  'test_audit_logger.c',
  link_with: signet_core,
  include_directories: signet_includes,
  dependencies: signet_deps + [in_tree_dep],
  c_args: signet_test_c_args,
  install: false,
)

test_bootstrap_contract = executable('test_bootstrap_contract',
  'test_bootstrap_contract.c',
  link_with: signet_core,
  include_directories: signet_includes,
  dependencies: signet_deps + [in_tree_dep],
  c_args: signet_test_c_args,
  install: false,
)

test_capability = executable('test_capability',
  'test_capability.c',
  link_with: signet_core,
  include_directories: signet_includes,
  dependencies: signet_deps + [in_tree_dep],
  c_args: signet_test_c_args,
  install: false,
)

test_config_reload = executable('test_config_reload',
  'test_config_reload.c',
  link_with: signet_core,
  include_directories: signet_includes,
  dependencies: signet_deps + [in_tree_dep],
  c_args: signet_test_c_args,
  install: false,
)

lease_prune_fixture = executable('lease_prune_fixture', 'lease_prune_fixture.c',
  link_with: signet_core, include_directories: signet_includes,
  dependencies: signet_deps + [in_tree_dep], c_args: signet_test_c_args, install: false)
test('lease_prune_daemon', find_program('python3'),
  args: [files('test_lease_prune_daemon.py'), signetd_exe, lease_prune_fixture], timeout: 45)

# Run the same real WebSocket queue-overflow regression against the libnostr
# archive consumed by the standalone signer.
if in_tree_found and ws_dep.found()
  queue_overflow_test = executable('test_reconnect_same_second',
    '../../libnostr/tests/test_reconnect_same_second.c',
    include_directories: [signet_includes, include_directories('../../tests/common')],
    dependencies: signet_deps + [in_tree_dep],
    install: false)
  test('libnostr_queue_overflow', queue_overflow_test,
    args: ['overflow'], timeout: 45, suite: ['libnostr', 'integration'])
  test('libnostr_rx_backpressure', queue_overflow_test,
    args: ['backpressure'], timeout: 45, suite: ['libnostr', 'integration'])
endif

# Live subscription continuity after EOSE (nostrc-c8rjw).
live_sub_fixture = executable('live_sub_fixture', 'live_sub_fixture.c',
  link_with: signet_core, include_directories: signet_includes,
  dependencies: signet_deps + [in_tree_dep], c_args: signet_test_c_args, install: false)
test('live_sub_daemon', find_program('python3'),
  args: [files('test_live_sub_daemon.py'), signetd_exe, live_sub_fixture], timeout: 120)
if get_option('signet_khatru_live_tests')
  test('khatru_live_sub', find_program('bash'),
    args: [meson.current_source_dir() / 'integration/test_khatru_live_sub.sh',
           signetd_exe.full_path(), signetctl_exe.full_path()],
    depends: [signetd_exe, signetctl_exe], suite: ['live', 'manual'], timeout: 900)
endif

test_relay_pool = executable('test_relay_pool_protocol',
  'test_relay_pool_protocol.c',
  link_with: signet_core,
  include_directories: [signet_includes, include_directories('../src')],
  dependencies: signet_deps + [in_tree_dep],
  c_args: signet_test_c_args,
  install: false,
)

# nostrc-tw7f: relay_pool_private.h, and libnostr's relay-private.h for its
# control-frame hook.
test_relay_pool_ok_lifetime = executable('test_relay_pool_ok_lifetime',
  'test_relay_pool_ok_lifetime.c',
  link_with: signet_core,
  include_directories: [signet_includes,
                        include_directories('../src', '../../libnostr/src')],
  dependencies: signet_deps + [in_tree_dep, dependency('threads')],
  c_args: signet_test_c_args,
  install: false,
)

test_signing_crypto = executable('test_signing_crypto',
  'test_signing_crypto.c',
  link_with: signet_core,
  include_directories: signet_includes,
  dependencies: signet_deps + [in_tree_dep],
  c_args: signet_test_c_args,
  install: false,
)

test_nostr_auth = executable('test_nostr_auth',
  'test_nostr_auth.c',
  link_with: signet_core,
  include_directories: signet_includes,
  dependencies: signet_deps + [in_tree_dep],
  c_args: signet_test_c_args,
  install: false,
)

test_store_lifecycle = executable('test_store_lifecycle',
  'test_store_lifecycle.c',
  link_with: signet_core,
  include_directories: signet_includes,
  dependencies: signet_deps + [in_tree_dep],
  c_args: signet_test_c_args,
  install: false,
)

test_store = executable('test_store',
  'test_store.c',
  link_with: signet_core,
  include_directories: signet_includes,
  dependencies: signet_deps + [in_tree_dep],
  c_args: signet_test_c_args,
  install: false,
)

test_key_store = executable('test_key_store',
  'test_key_store.c',
  link_with: signet_core,
  include_directories: signet_includes,
  dependencies: signet_deps + [in_tree_dep],
  c_args: signet_test_c_args,
  install: false,
)

test_db_migration = executable('test_db_migration',
  'test_db_migration.c',
  link_with: signet_core,
  include_directories: signet_includes,
  dependencies: signet_deps + [in_tree_dep],
  c_args: signet_test_c_args,
  install: false,
)

test_adopt_existing = executable('test_adopt_existing',
  'test_adopt_existing.c',
  link_with: signet_core,
  include_directories: signet_includes,
  dependencies: signet_deps + [in_tree_dep],
  c_args: signet_test_c_args,
  install: false,
)

test_reissue_connect = executable('test_reissue_connect',
  'test_reissue_connect.c',
  link_with: signet_core,
  include_directories: signet_includes,
  dependencies: signet_deps + [in_tree_dep],
  c_args: signet_test_c_args,
  install: false,
)

backend_admission_fixture = executable('backend_admission_fixture',
  'backend_admission_fixture.c',
  link_with: signet_core,
  include_directories: signet_includes,
  dependencies: signet_deps + [in_tree_dep],
  install: false,
)

test_backend_admission = executable('test_backend_admission',
  'test_backend_admission.c',
  link_with: signet_core,
  include_directories: signet_includes,
  dependencies: signet_deps + [in_tree_dep],
  install: false,
)

test_mgmt_replay = executable('test_mgmt_replay',
  'test_mgmt_replay.c',
  link_with: signet_core,
  include_directories: [signet_includes, include_directories('../src')],
  dependencies: signet_deps + [in_tree_dep],
  c_args: signet_test_c_args,
  install: false,
)

test_pubkey_backfill = executable('test_pubkey_backfill',
  'test_pubkey_backfill.c',
  link_with: signet_core,
  include_directories: signet_includes,
  dependencies: signet_deps + [in_tree_dep],
  c_args: signet_test_c_args,
  install: false,
)

test_reissue_self_service = executable('test_reissue_self_service',
  'test_reissue_self_service.c',
  link_with: signet_core,
  include_directories: signet_includes,
  dependencies: signet_deps + [in_tree_dep],
  c_args: signet_test_c_args,
  install: false,
)

# key_store_private.h: cache-only bindings (nostrc-xjznk).
test_client_bindings = executable('test_client_bindings',
  'test_client_bindings.c',
  link_with: signet_core,
  include_directories: [signet_includes, include_directories('../src')],
  dependencies: signet_deps + [in_tree_dep],
  c_args: signet_test_c_args,
  install: false,
)

# mgmt_protocol_test_hooks.h: management reply observer (test-hooks builds).
test_credential_lifecycle = executable('test_credential_lifecycle',
  'test_credential_lifecycle.c',
  link_with: signet_core,
  include_directories: [signet_includes, include_directories('../src')],
  dependencies: signet_deps + [in_tree_dep],
  c_args: signet_test_c_args,
  install: false,
)

test_credential_access = executable('test_credential_access',
  'test_credential_access.c',
  link_with: signet_core,
  include_directories: signet_includes,
  dependencies: signet_deps + [in_tree_dep],
  c_args: signet_test_c_args,
  install: false,
)

test_cli_secret_output = executable('test_cli_secret_output',
  'test_cli_secret_output.c',
  link_with: signet_core,
  include_directories: signet_includes,
  dependencies: signet_deps + [in_tree_dep],
  c_args: signet_test_c_args,
  install: false,
)

test_git_credential = executable('test_git_credential',
  'test_git_credential.c',
  link_with: signet_core,
  include_directories: signet_includes,
  dependencies: signet_deps + [in_tree_dep],
  c_args: signet_test_c_args,
  install: false,
)

test_backup_restore = executable('test_backup_restore',
  'test_backup_restore.c',
  link_with: signet_core,
  include_directories: signet_includes,
  dependencies: signet_deps + [in_tree_dep],
  c_args: signet_test_c_args,
  install: false,
)

test_item3_concurrency = executable('test_item3_concurrency',
  'test_item3_concurrency.c',
  link_with: signet_core,
  include_directories: signet_includes,
  dependencies: signet_deps + [in_tree_dep],
  c_args: signet_test_c_args,
  install: false,
)

# fp-3126 guard: fail the suite if a bare assert() reappears in the test tree.
test('no_bare_assert', find_program('sh'),
  args: [meson.current_source_dir() / 'check_no_bare_assert.sh',
         meson.current_source_dir()])

# fp-52iq guard: fail the suite if the CMake and meson test lists drift apart
# again. Enforces the parity rule at the top of this file.
if host_machine.system() == 'linux'
  test('linux_hardening', find_program('python3'),
    args: [meson.current_source_dir() / 'check_linux_hardening.py', signetd_exe.full_path()],
    depends: signetd_exe)
endif

test('test_list_parity', find_program('sh'),
  args: [meson.current_source_dir() / 'check_test_parity.sh',
         meson.current_source_dir()])

test('signet_smoke', test_exe)
test('health_readiness', test_health_readiness_exe)
test('replay_cache', test_replay)
test('ssh_agent_wire', test_ssh_agent_wire)
test('policy_engine', test_policy)
test('audit_logger', test_audit)
test('bootstrap_contract', test_bootstrap_contract)
test('capability', test_capability)
  test('relay_pool_protocol', test_relay_pool)
  test('relay_pool_wire', find_program('python3'),
    args: [meson.current_source_dir() / 'test_relay_pool_wire.py',
           test_relay_pool.full_path(), signetctl_exe.full_path()],
    depends: [test_relay_pool, signetctl_exe], timeout: 60)
# Freed memory is scribbled (macOS) or perturbed (glibc), so reading an OK
# callback's freed data fails without ASan too.
test('relay_pool_ok_lifetime', test_relay_pool_ok_lifetime, timeout: 60,
  env: ['MallocScribble=1', 'MALLOC_PERTURB_=165'])
test('config_reload', test_config_reload, timeout: 60)
test('replay_reload_race', test_replay_reload_race, timeout: 30)
test('signing_crypto', test_signing_crypto)
test('nostr_auth', test_nostr_auth)
test('store_lifecycle', test_store_lifecycle)
test('store', test_store)
test('key_store', test_key_store)
test('db_migration', test_db_migration)
test('adopt_existing', test_adopt_existing)
test('reissue_connect', test_reissue_connect)
test('mgmt_replay', test_mgmt_replay)
test('mgmt_agent_id', test_mgmt_replay, args: ['--agent-id'])
if get_option('signet_enable_test_hooks')
  test('mgmt_result_json', test_mgmt_replay, args: ['--result-json'])
  test('nip46_result_json', test_client_bindings, args: ['--result-json'])
endif
test('backend_admission', test_backend_admission)
test('pubkey_backfill', test_pubkey_backfill)
test('reissue_self_service', test_reissue_self_service)
test('client_bindings', test_client_bindings)
test('credential_lifecycle', test_credential_lifecycle)
test('credential_access', test_credential_access)
test('cli_secret_output', test_cli_secret_output)
test('git_credential', test_git_credential)
test('signetctl_credentials', find_program('sh'),
  args: [meson.current_source_dir() / 'test_signetctl_credentials.sh',
         signetctl_exe.full_path(), test_key_store.full_path()],
  depends: [signetctl_exe, test_key_store])
test('item3_concurrency', test_item3_concurrency, timeout: 60)
test('backup_restore', test_backup_restore, args: [signetctl_exe.full_path()],
  depends: signetctl_exe, timeout: 60)

if get_option('signet_enable_passkeys')
  test_store_passkeys = executable('test_store_passkeys',
    'test_store_passkeys.c',
    '../src/store_passkeys.c',
    include_directories: signet_includes + [include_directories('../src')],
    dependencies: [openssl_dep, sqlite3_dep, sodium_dep],
    c_args: signet_test_c_args,
    install: false,
  )
  test('store_passkeys', test_store_passkeys)

  test_fido_service = executable('test_fido_service',
    'test_fido_service.c',
    '../src/fido.c',
    '../src/fido_crypto_openssl.c',
    '../src/fido_cbor.c',
    '../src/store_passkeys.c',
    include_directories: signet_includes + [include_directories('../src')],
    dependencies: [glib_dep, json_dep, openssl_dep, sqlite3_dep, sodium_dep, cbor_dep],
    c_args: signet_test_c_args,
    install: false,
  )
  test('fido_service', test_fido_service)

  test_fido_ctaphid = executable('test_fido_ctaphid',
    'test_fido_ctaphid.c',
    link_with: signet_core,
    include_directories: signet_includes,
    dependencies: signet_deps,
    c_args: signet_test_c_args,
    install: false,
  )
  test('fido_ctaphid', test_fido_ctaphid)

  test_fido_interop_json = executable('test_fido_interop_json',
    'test_fido_interop_json.c',
    '../src/fido.c',
    '../src/fido_crypto_openssl.c',
    '../src/fido_cbor.c',
    '../src/store_passkeys.c',
    include_directories: signet_includes + [include_directories('../src')],
    dependencies: [glib_dep, json_dep, openssl_dep, sqlite3_dep, sodium_dep, cbor_dep],
    c_args: signet_test_c_args,
    install: false,
  )
  test('fido_interop_external', find_program('bash'),
    args: [meson.current_source_dir() / 'run_fido_interop_external_check.sh',
           test_fido_interop_json.full_path(),
           meson.current_build_dir() / 'phase3_interop'],
    depends: test_fido_interop_json,
    timeout: 180,
  )
endif

# Management ingress boundary regression (nostrc-a7p6i; separate ownership).
test('mgmt_ingress_wire', find_program('python3'),
  args: [meson.current_source_dir() / 'test_mgmt_ingress_wire.py',
         test_mgmt_replay.full_path()],
  depends: test_mgmt_replay,
  timeout: 30,
)
  # End management ingress boundary block.
if get_option('signet_enable_test_hooks')
  test('mgmt_delivery_json', find_program('python3'),
    args: [meson.current_source_dir() / 'test_mgmt_ingress_wire.py',
           test_mgmt_replay.full_path(), '--delivery-json'],
    depends: test_mgmt_replay, timeout: 30)
endif
  test('backend_admission_daemon', find_program('python3'),
    args: [meson.current_source_dir() / 'test_backend_admission_daemon.py',
           signetd_exe.full_path(), backend_admission_fixture.full_path()],
    depends: [signetd_exe, backend_admission_fixture],
    timeout: 45,
  )

signet_fips_fixtures = []
if signet_enable_fips
  signet_fips_fixtures += executable('signet_fips_peer', 'test_nip46_fips.c',
    include_directories: signet_includes + [include_directories('../../nips/nip46/src/fips')],
    link_with: fips_adapter,
    dependencies: signet_deps + [in_tree_dep] + fips_deps,
    install: false)
endif
test('signet_nip46_fips_daemon', find_program('python3'),
  args: [files('test_nip46_fips_daemon.py'), signetd_exe, signetctl_exe,
         backend_admission_fixture] + signet_fips_fixtures,
  timeout: 100)

test('durable_replay_daemon', find_program('python3'),
  args: [files('test_durable_replay_daemon.py'), signetd_exe, backend_admission_fixture],
  timeout: 45)

# Same deallocation-boundary regression as CMake; compile real management code.
test_secret_json = executable('test_secret_json',
  'test_secret_json.c', '../src/secret_json.c',
  link_with: signet_core, include_directories: signet_includes,
  dependencies: signet_deps + [in_tree_dep],
  c_args: signet_test_c_args + ['-DSIGNET_ENABLE_TEST_HOOKS=1'], install: false)
test('secret_json', test_secret_json)

test_bootstrap_wipe = executable('test_bootstrap_wipe',
  'test_bootstrap_wipe.c', '../src/secret_json.c',
  link_with: signet_core, include_directories: signet_includes,
  dependencies: signet_deps + [in_tree_dep],
  c_args: signet_test_c_args + ['-DSIGNET_ENABLE_TEST_HOOKS=1'], install: false)
test('bootstrap_wipe', test_bootstrap_wipe)

# Script returns 77 (Meson's visible skip convention) when AWS CLI is absent.
test('backup_upload', find_program('python3'),
  args: [files('test_backup_upload.py')], timeout: 90)
