# SPDX-License-Identifier: MIT
#
# Signet tests
#
# PARITY RULE (fp-52iq): this file and tests/meson.build must build and run the
# same test set. Six tests plus test_signetctl_credentials.sh once existed only
# under meson, so the CMake CI that ships the project silently covered less than
# the developer build -- the same "green but never executed" gap as fp-3126.
# Add a test to BOTH lists, or record the reason for the omission next to it.

# fp-3126: the repo builds Release, which defines NDEBUG, under which
# assert(expr) expands to ((void)0) and never evaluates its argument. The
# signet suite used bare assert() for side-effecting setup calls, so ctest
# passed having executed nothing. Tests now use CHECK() from test_check.h,
# but keep asserts live in test translation units as a second line of
# defence -- a test file that forgets the header still gets working checks.
# Directory-scoped, so it also covers ../src sources compiled into tests.
if (NOT MSVC)
  add_compile_options(-UNDEBUG)
endif()

# One helper so every test gets the same link and include set that meson's
# `signet_deps + signet_includes` provides. Previously each test hand-listed a
# subset of libraries, which is what let the two build systems drift: adding a
# test to CMake meant reproducing a 15-line block, so it was easy to skip.
function(signet_add_test_executable name)
  if (ARGN)
    add_executable(${name} ${ARGN})
  else()
    add_executable(${name} ${name}.c)
  endif()
  target_link_libraries(${name} PRIVATE signet_core)
  target_include_directories(${name} PRIVATE
    ${CMAKE_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/libnostr/include
    ${CMAKE_SOURCE_DIR}/libgo/include
    ${CMAKE_SOURCE_DIR}/nips/nip04/include
    ${CMAKE_SOURCE_DIR}/nips/nip17/include
    ${CMAKE_SOURCE_DIR}/nips/nip19/include
    ${CMAKE_SOURCE_DIR}/nips/nip44/include
    ${CMAKE_SOURCE_DIR}/nips/nip46/include
  )
  foreach (dep nostr nip19 nip44 nip04 nip11 nostr_nip17_core nostr_nip46_core)
    if (TARGET ${dep})
      target_link_libraries(${name} PRIVATE ${dep})
    endif()
  endforeach()
  foreach (pcdep GLIB JSON_GLIB SQLITE3 SODIUM)
    if (TARGET PkgConfig::${pcdep})
      target_link_libraries(${name} PRIVATE PkgConfig::${pcdep})
    endif()
  endforeach()
endfunction()

# Test executables. Keep in step with the executable() list in meson.build.
signet_add_test_executable(test_signet_smoke)             # smoke
signet_add_test_executable(test_health_readiness)
signet_add_test_executable(test_signetctl_intent)
add_test(NAME signetctl_intent COMMAND test_signetctl_intent)
signet_add_test_executable(test_secret_input)
signet_add_test_executable(test_http_listen)
signet_add_test_executable(test_bootstrap_security)
add_test(NAME bootstrap_security COMMAND test_bootstrap_security)
signet_add_test_executable(test_challenge_transports)
add_test(NAME challenge_transports COMMAND test_challenge_transports)
signet_add_test_executable(test_nip5l_wire)
add_test(NAME nip5l_wire COMMAND test_nip5l_wire)
set_tests_properties(nip5l_wire PROPERTIES TIMEOUT 60)
signet_add_test_executable(test_nip5l_wipe test_nip5l_wire.c
  ../src/nip5l_transport.c ../src/secret_json.c)
target_compile_definitions(test_nip5l_wipe PRIVATE SIGNET_ENABLE_TEST_HOOKS=1)
add_test(NAME nip5l_wipe COMMAND test_nip5l_wipe)
set_tests_properties(nip5l_wipe PROPERTIES TIMEOUT 60)
signet_add_test_executable(test_nip5l_line_cap)
add_test(NAME nip5l_line_cap COMMAND test_nip5l_line_cap)
set_tests_properties(nip5l_line_cap PROPERTIES TIMEOUT 60)
signet_add_test_executable(test_http_routes)
add_test(NAME secret_input COMMAND test_secret_input)
add_test(NAME http_listen COMMAND test_http_listen)
add_test(NAME http_routes COMMAND test_http_routes)
add_test(NAME daemon_startup COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/test_daemon_startup.sh $<TARGET_FILE:signetd> $<TARGET_FILE:signetctl>)
set_tests_properties(daemon_startup PROPERTIES TIMEOUT 120)
signet_add_test_executable(test_dbus_tcp)
add_test(NAME dbus_tcp_daemon COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/test_dbus_tcp_daemon.py
  $<TARGET_FILE:signetd> $<TARGET_FILE:test_dbus_tcp>)
set_tests_properties(dbus_tcp_daemon PROPERTIES TIMEOUT 120)
add_test(NAME dbus_tcp_authorized COMMAND test_dbus_tcp)
set_tests_properties(dbus_tcp_authorized PROPERTIES TIMEOUT 30)
# Stock daemon: exercise the production [uid_map] resolver, not the fixture override.
if (NOT SIGNET_ENABLE_TEST_HOOKS)
  signet_add_test_executable(credential_grants_fixture)
  find_package(Python3 REQUIRED COMPONENTS Interpreter)
  add_test(NAME dbus_credential_grants COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_CURRENT_SOURCE_DIR}/test_dbus_credential_grants.py
    $<TARGET_FILE:signetd> $<TARGET_FILE:credential_grants_fixture>
    ${signet_session_exchange_enabled})
  set_tests_properties(dbus_credential_grants PROPERTIES TIMEOUT 90)
  if (COMMAND nostrc_describe_test)
    nostrc_describe_test(dbus_credential_grants OWNER signet TARGETS signetd credential_grants_fixture
      INPUTS "${CMAKE_CURRENT_SOURCE_DIR}/test_dbus_credential_grants.py")
  endif()
  if (SIGNET_ENABLE_PASSKEYS)
    add_test(NAME dbus_passkey_grants COMMAND ${Python3_EXECUTABLE}
      ${CMAKE_CURRENT_SOURCE_DIR}/test_dbus_credential_grants.py
      $<TARGET_FILE:signetd> $<TARGET_FILE:credential_grants_fixture> --passkeys)
    set_tests_properties(dbus_passkey_grants PROPERTIES TIMEOUT 90)
    if (COMMAND nostrc_describe_test)
      nostrc_describe_test(dbus_passkey_grants OWNER signet TARGETS signetd credential_grants_fixture
        INPUTS "${CMAKE_CURRENT_SOURCE_DIR}/test_dbus_credential_grants.py")
    endif()
  endif()
endif()
signet_add_test_executable(test_replay_cache)
signet_add_test_executable(test_replay_reload_race)
signet_add_test_executable(test_ssh_agent_wire)
signet_add_test_executable(test_memory_hardening)
add_test(NAME memory_hardening COMMAND test_memory_hardening)
signet_add_test_executable(test_policy_engine)
signet_add_test_executable(test_audit_logger)
signet_add_test_executable(test_bootstrap_contract)       # bootstrap/auth contract
signet_add_test_executable(test_store)                    # store CRUD
signet_add_test_executable(test_key_store)
signet_add_test_executable(test_nostr_auth)               # challenge store
signet_add_test_executable(test_capability)               # policy registry
signet_add_test_executable(test_relay_pool_protocol)      # NPA-11
  target_include_directories(test_relay_pool_protocol PRIVATE ${CMAKE_SOURCE_DIR}/signet/src)
signet_add_test_executable(test_relay_pool_ok_lifetime)   # nostrc-tw7f
# This white-box control-frame injection is not part of the installed ABI.
# Use one core implementation: the ordinary signet_core link interface would
# also load the production core DSO through libjson/nip19/nip11. Compile those
# same codec sources into this test and use only Signet's archive and imported
# external dependencies. Meson's in-tree route already uses static archives.
if(BUILD_SHARED_LIBS)
  set(_whitebox test_relay_pool_ok_lifetime)
  set_property(TARGET ${_whitebox} PROPERTY LINK_LIBRARIES "")
  # libjson's imported Jansson target is directory-scoped; resolve it here too.
  pkg_check_modules(SIGNET_WHITEBOX_JANSSON REQUIRED IMPORTED_TARGET jansson)
  target_link_libraries(${_whitebox} PRIVATE PkgConfig::SIGNET_WHITEBOX_JANSSON)
  target_link_libraries(${_whitebox} PRIVATE
    $<TARGET_FILE:signet_core> $<TARGET_FILE:nip04> $<TARGET_FILE:nostr_nip44_core>
    nostr_internal_test)
  add_dependencies(${_whitebox} signet_core nip04 nostr_nip44_core)
  target_include_directories(${_whitebox} PRIVATE
    $<TARGET_PROPERTY:signet_core,INCLUDE_DIRECTORIES>)
  target_compile_definitions(${_whitebox} PRIVATE NOSTR_JSON_STATIC_DEFINE
    $<TARGET_PROPERTY:signet_core,COMPILE_DEFINITIONS>)
  foreach(_codec IN ITEMS nostr_json nip19 nip11)
    get_target_property(_codec_dir ${_codec} SOURCE_DIR)
    get_target_property(_codec_sources ${_codec} SOURCES)
    foreach(_source IN LISTS _codec_sources)
      if(NOT IS_ABSOLUTE "${_source}")
        set(_source "${_codec_dir}/${_source}")
      endif()
      target_sources(${_whitebox} PRIVATE "${_source}")
    endforeach()
    target_include_directories(${_whitebox} PRIVATE
      $<TARGET_PROPERTY:${_codec},INCLUDE_DIRECTORIES>)
  endforeach()
  foreach(_library IN ITEMS signet_core nostr_json nip11)
    get_target_property(_links ${_library} LINK_LIBRARIES)
    foreach(_dep IN LISTS _links)
      if(TARGET ${_dep})
        get_target_property(_imported ${_dep} IMPORTED)
        if(_imported)
          target_link_libraries(${_whitebox} PRIVATE ${_dep})
        endif()
      endif()
    endforeach()
  endforeach()
endif()
# relay_pool_private.h, and libnostr's relay-private.h for its control-frame
# hook (nostr_relay_dispatch_control_envelope).
target_include_directories(test_relay_pool_ok_lifetime PRIVATE
  ${CMAKE_SOURCE_DIR}/signet/src ${CMAKE_SOURCE_DIR}/libnostr/src)
if (TARGET Threads::Threads)
  target_link_libraries(test_relay_pool_ok_lifetime PRIVATE Threads::Threads)
endif()
signet_add_test_executable(test_config_reload)            # SIGHUP reload (fp-56t)
signet_add_test_executable(test_signing_crypto)           # NIP-44 round-trip
signet_add_test_executable(test_store_lifecycle)          # audit chain, revoke precedence
signet_add_test_executable(test_db_migration)             # plaintext -> SQLCipher
signet_add_test_executable(test_adopt_existing)
signet_add_test_executable(test_reissue_connect)
# Test-local observer implementation; production helper has no observer unless
# the explicit test-hook build is selected. This compiles real management code.
signet_add_test_executable(test_bootstrap_wipe test_bootstrap_wipe.c ../src/secret_json.c)
target_compile_definitions(test_bootstrap_wipe PRIVATE SIGNET_ENABLE_TEST_HOOKS=1)
add_test(NAME bootstrap_wipe COMMAND test_bootstrap_wipe)
signet_add_test_executable(test_secret_json test_secret_json.c ../src/secret_json.c)
target_compile_definitions(test_secret_json PRIVATE SIGNET_ENABLE_TEST_HOOKS=1)
add_test(NAME secret_json COMMAND test_secret_json)
signet_add_test_executable(test_mgmt_replay)
signet_add_test_executable(test_backend_admission)
signet_add_test_executable(backend_admission_fixture backend_admission_fixture.c)
signet_add_test_executable(test_pubkey_backfill)          # legacy agents.pubkey backfill
signet_add_test_executable(test_reissue_self_service)
signet_add_test_executable(test_client_bindings)          # persistent NIP-46 bindings
if (SIGNET_ENABLE_TEST_HOOKS)
  target_compile_definitions(test_client_bindings PRIVATE SIGNET_ENABLE_TEST_HOOKS=1)
endif()
# key_store_private.h: cache-only bindings (nostrc-xjznk).
target_include_directories(test_client_bindings PRIVATE ${CMAKE_SOURCE_DIR}/signet/src)
signet_add_test_executable(test_credential_lifecycle)
if (SIGNET_ENABLE_TEST_HOOKS)
  # mgmt_protocol_test_hooks.h: management reply observer.
  target_compile_definitions(test_credential_lifecycle PRIVATE SIGNET_ENABLE_TEST_HOOKS=1)
  target_include_directories(test_credential_lifecycle PRIVATE ${CMAKE_SOURCE_DIR}/signet/src)
endif()
signet_add_test_executable(test_credential_access)
signet_add_test_executable(test_cli_secret_output)
signet_add_test_executable(test_git_credential)
signet_add_test_executable(test_backup_restore)
signet_add_test_executable(test_item3_concurrency)        # connection/port robustness

if (SIGNET_ENABLE_PASSKEYS)
  add_executable(test_store_passkeys
    test_store_passkeys.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/store_passkeys.c
  )
  target_include_directories(test_store_passkeys PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../include
    ${CMAKE_CURRENT_SOURCE_DIR}/../src
  )
  target_link_libraries(test_store_passkeys PRIVATE OpenSSL::Crypto)
  if (TARGET PkgConfig::SQLITE3)
    target_link_libraries(test_store_passkeys PRIVATE PkgConfig::SQLITE3)
  else()
    target_link_libraries(test_store_passkeys PRIVATE sqlite3)
  endif()
  if (TARGET PkgConfig::SODIUM)
    target_link_libraries(test_store_passkeys PRIVATE PkgConfig::SODIUM)
  else()
    target_link_libraries(test_store_passkeys PRIVATE sodium)
  endif()

  add_executable(test_fido_service
    test_fido_service.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/fido.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/fido_crypto_openssl.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/fido_cbor.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/store_passkeys.c
  )
  target_include_directories(test_fido_service PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../include
    ${CMAKE_CURRENT_SOURCE_DIR}/../src
  )
  target_compile_definitions(test_fido_service PRIVATE SIGNET_ENABLE_PASSKEYS=1)
  target_link_libraries(test_fido_service PRIVATE OpenSSL::Crypto PkgConfig::LIBCBOR)
  if (TARGET PkgConfig::GLIB)
    target_link_libraries(test_fido_service PRIVATE PkgConfig::GLIB)
  endif()
  if (TARGET PkgConfig::JSON_GLIB)
    target_link_libraries(test_fido_service PRIVATE PkgConfig::JSON_GLIB)
  endif()
  if (TARGET PkgConfig::SQLITE3)
    target_link_libraries(test_fido_service PRIVATE PkgConfig::SQLITE3)
  else()
    target_link_libraries(test_fido_service PRIVATE sqlite3)
  endif()
  if (TARGET PkgConfig::SODIUM)
    target_link_libraries(test_fido_service PRIVATE PkgConfig::SODIUM)
  else()
    target_link_libraries(test_fido_service PRIVATE sodium)
  endif()

  add_executable(test_fido_ctaphid test_fido_ctaphid.c)
  target_link_libraries(test_fido_ctaphid PRIVATE signet_core PkgConfig::LIBCBOR)

  add_executable(test_fido_interop_json
    test_fido_interop_json.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/fido.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/fido_crypto_openssl.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/fido_cbor.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/store_passkeys.c
  )
  target_include_directories(test_fido_interop_json PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../include
    ${CMAKE_CURRENT_SOURCE_DIR}/../src
  )
  target_compile_definitions(test_fido_interop_json PRIVATE SIGNET_ENABLE_PASSKEYS=1)
  target_link_libraries(test_fido_interop_json PRIVATE OpenSSL::Crypto PkgConfig::LIBCBOR)
  if (TARGET PkgConfig::GLIB)
    target_link_libraries(test_fido_interop_json PRIVATE PkgConfig::GLIB)
  endif()
  if (TARGET PkgConfig::JSON_GLIB)
    target_link_libraries(test_fido_interop_json PRIVATE PkgConfig::JSON_GLIB)
  endif()
  if (TARGET PkgConfig::SQLITE3)
    target_link_libraries(test_fido_interop_json PRIVATE PkgConfig::SQLITE3)
  else()
    target_link_libraries(test_fido_interop_json PRIVATE sqlite3)
  endif()
  if (TARGET PkgConfig::SODIUM)
    target_link_libraries(test_fido_interop_json PRIVATE PkgConfig::SODIUM)
  else()
    target_link_libraries(test_fido_interop_json PRIVATE sodium)
  endif()
endif()

# Register tests with CTest. Keep in step with the test() list in meson.build.

# fp-3126 guard: fail the suite if a bare assert() reappears anywhere in the
# signet test tree. Catches new test files that never include test_check.h.
add_test(NAME no_bare_assert
  COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/check_no_bare_assert.sh ${CMAKE_CURRENT_SOURCE_DIR})

# fp-52iq guard: fail the suite if the CMake and meson test lists drift apart
# again. Enforces the parity rule at the top of this file.
add_test(NAME test_list_parity
  COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/check_test_parity.sh ${CMAKE_CURRENT_SOURCE_DIR})
if(COMMAND nostrc_describe_test)
  nostrc_describe_test(no_bare_assert OWNER signet
    INPUTS "${CMAKE_CURRENT_SOURCE_DIR}/check_no_bare_assert.sh" "${CMAKE_CURRENT_SOURCE_DIR}")
  nostrc_describe_test(test_list_parity OWNER signet
    INPUTS "${CMAKE_CURRENT_SOURCE_DIR}/check_test_parity.sh"
      "${CMAKE_CURRENT_SOURCE_DIR}/CMakeLists.txt" "${CMAKE_CURRENT_SOURCE_DIR}/meson.build")
endif()

add_test(NAME signet_smoke COMMAND test_signet_smoke)
add_test(NAME health_readiness COMMAND test_health_readiness)
add_test(NAME replay_cache COMMAND test_replay_cache)
add_test(NAME replay_reload_race COMMAND test_replay_reload_race)
set_tests_properties(replay_reload_race PROPERTIES TIMEOUT 30)
add_test(NAME ssh_agent_wire COMMAND test_ssh_agent_wire)
add_test(NAME policy_engine COMMAND test_policy_engine)
add_test(NAME audit_logger COMMAND test_audit_logger)
add_test(NAME bootstrap_contract COMMAND test_bootstrap_contract)
add_test(NAME store COMMAND test_store)
add_test(NAME key_store COMMAND test_key_store)
add_test(NAME nostr_auth COMMAND test_nostr_auth)
add_test(NAME capability COMMAND test_capability)
  add_test(NAME relay_pool_protocol COMMAND test_relay_pool_protocol)
  find_package(Python3 REQUIRED COMPONENTS Interpreter)
  add_test(NAME backup_upload COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_CURRENT_SOURCE_DIR}/test_backup_upload.py)
  set_tests_properties(backup_upload PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 90)
  if(COMMAND nostrc_describe_test)
    nostrc_describe_test(backup_upload OWNER signet
      INPUTS "${CMAKE_CURRENT_SOURCE_DIR}/test_backup_upload.py"
             "${CMAKE_CURRENT_SOURCE_DIR}/../deploy/ops.py")
  endif()
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_test(NAME linux_hardening COMMAND ${Python3_EXECUTABLE}
      ${CMAKE_CURRENT_SOURCE_DIR}/check_linux_hardening.py $<TARGET_FILE:signetd>)
    if(COMMAND nostrc_describe_test)
      nostrc_describe_test(linux_hardening OWNER signet
        INPUTS "${CMAKE_CURRENT_SOURCE_DIR}/check_linux_hardening.py")
    endif()
  endif()
  add_test(NAME relay_pool_wire COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_CURRENT_SOURCE_DIR}/test_relay_pool_wire.py
    $<TARGET_FILE:test_relay_pool_protocol> $<TARGET_FILE:signetctl>)
  set_tests_properties(relay_pool_wire PROPERTIES TIMEOUT 60)
  if(COMMAND nostrc_describe_test)
    nostrc_describe_test(relay_pool_wire OWNER signet TARGETS test_relay_pool_protocol signetctl
      INPUTS "${CMAKE_CURRENT_SOURCE_DIR}/test_relay_pool_wire.py")
  endif()
add_test(NAME relay_pool_ok_lifetime COMMAND test_relay_pool_ok_lifetime)
# Freed memory is scribbled (macOS) or perturbed (glibc), so reading an OK
# callback's freed data fails without ASan too.
set_tests_properties(relay_pool_ok_lifetime PROPERTIES
  TIMEOUT 60 ENVIRONMENT "MallocScribble=1;MALLOC_PERTURB_=165")
add_test(NAME config_reload COMMAND test_config_reload)
add_test(NAME signing_crypto COMMAND test_signing_crypto)
add_test(NAME store_lifecycle COMMAND test_store_lifecycle)
add_test(NAME db_migration COMMAND test_db_migration)
add_test(NAME adopt_existing COMMAND test_adopt_existing)
add_test(NAME reissue_connect COMMAND test_reissue_connect)
add_test(NAME mgmt_replay COMMAND test_mgmt_replay)
add_test(NAME mgmt_agent_id COMMAND test_mgmt_replay --agent-id)
if (SIGNET_ENABLE_TEST_HOOKS)
  target_compile_definitions(test_mgmt_replay PRIVATE SIGNET_ENABLE_TEST_HOOKS=1)
  target_include_directories(test_mgmt_replay PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src)
  add_test(NAME mgmt_result_json COMMAND test_mgmt_replay --result-json)
  add_test(NAME nip46_result_json COMMAND test_client_bindings --result-json)
endif()
add_test(NAME backend_admission COMMAND test_backend_admission)
add_test(NAME pubkey_backfill COMMAND test_pubkey_backfill)
add_test(NAME reissue_self_service COMMAND test_reissue_self_service)
add_test(NAME client_bindings COMMAND test_client_bindings)
add_test(NAME credential_lifecycle COMMAND test_credential_lifecycle)
add_test(NAME credential_access COMMAND test_credential_access)
add_test(NAME cli_secret_output COMMAND test_cli_secret_output)
add_test(NAME git_credential COMMAND test_git_credential)
add_test(NAME signetctl_credentials
  COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/test_signetctl_credentials.sh $<TARGET_FILE:signetctl> $<TARGET_FILE:test_key_store>)
if(COMMAND nostrc_describe_test)
  nostrc_describe_test(signetctl_credentials OWNER signet TARGETS signetctl
    INPUTS "${CMAKE_CURRENT_SOURCE_DIR}/test_signetctl_credentials.sh")
endif()
add_test(NAME backup_restore COMMAND test_backup_restore $<TARGET_FILE:signetctl>)
add_dependencies(test_backup_restore signetctl)
add_test(NAME item3_concurrency COMMAND test_item3_concurrency)

# Match the meson timeouts for the three tests that do real socket/threading
# work; CTest's default is 1500s, which would let a hang stall CI.
set_tests_properties(config_reload item3_concurrency backup_restore
  PROPERTIES TIMEOUT 60)

if (SIGNET_ENABLE_PASSKEYS)
  add_test(NAME store_passkeys COMMAND test_store_passkeys)
  add_test(NAME fido_service COMMAND test_fido_service)
  add_test(NAME fido_ctaphid COMMAND test_fido_ctaphid)
  add_test(NAME fido_interop_external
    COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/run_fido_interop_external_check.sh $<TARGET_FILE:test_fido_interop_json> ${CMAKE_CURRENT_BINARY_DIR}/phase3_interop)

  # CMake-only, deliberately: needs a live session D-Bus and real hardware
  # interaction, so it is registered DISABLED for manual invocation and has no
  # meson counterpart. Not part of the parity rule above.
  add_test(NAME live_dbus_interop_manual
    COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/interop/run_live_dbus_interop.sh)
  set_tests_properties(live_dbus_interop_manual PROPERTIES
    DISABLED TRUE
    LABELS "manual;interop;dbus;passkeys")
endif()

# W3/W4 deployment packaging and explicitly enabled live drills (separate ownership).
option(SIGNET_DEPLOYMENT_LIVE_TESTS "Run destructive operator-configured live deployment drill" OFF)
signet_add_test_executable(nip46_reference_client integration/nip46_reference_client.c)
add_test(NAME deployment_contract
  COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/test_deployment_smoke.sh --static)
if(COMMAND nostrc_describe_test)
  nostrc_describe_test(deployment_contract OWNER signet
    INPUTS "${CMAKE_CURRENT_SOURCE_DIR}/test_deployment_smoke.sh"
           "${CMAKE_CURRENT_SOURCE_DIR}/test_deployment_contract.py"
           "${CMAKE_CURRENT_SOURCE_DIR}/../deploy"
           "${CMAKE_CURRENT_SOURCE_DIR}/../Dockerfile"
    REQUIRES python3_jsonschema)
endif()
add_test(NAME production_roundtrip
  COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/integration/test_production_roundtrip.sh $<TARGET_FILE:nip46_reference_client>)
set_tests_properties(production_roundtrip PROPERTIES LABELS "live;manual;deployment" TIMEOUT 600)
if (NOT SIGNET_DEPLOYMENT_LIVE_TESTS)
  set_tests_properties(production_roundtrip PROPERTIES DISABLED TRUE)
endif()
# End W3/W4 block.

# Management ingress boundary regression (nostrc-a7p6i; separate ownership).
add_test(NAME mgmt_ingress_wire COMMAND ${Python3_EXECUTABLE}
  ${CMAKE_CURRENT_SOURCE_DIR}/test_mgmt_ingress_wire.py $<TARGET_FILE:test_mgmt_replay>)
set_tests_properties(mgmt_ingress_wire PROPERTIES TIMEOUT 30)
if(COMMAND nostrc_describe_test)
  nostrc_describe_test(mgmt_ingress_wire OWNER signet TARGETS test_mgmt_replay
    INPUTS "${CMAKE_CURRENT_SOURCE_DIR}/test_mgmt_ingress_wire.py"
           "${CMAKE_CURRENT_SOURCE_DIR}/test_relay_pool_wire.py")
endif()
# End management ingress boundary block.

if (SIGNET_ENABLE_TEST_HOOKS)
  add_test(NAME mgmt_delivery_json COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_CURRENT_SOURCE_DIR}/test_mgmt_ingress_wire.py $<TARGET_FILE:test_mgmt_replay>
    --delivery-json)
  set_tests_properties(mgmt_delivery_json PROPERTIES TIMEOUT 30)
  if(COMMAND nostrc_describe_test)
    nostrc_describe_test(mgmt_delivery_json OWNER signet TARGETS test_mgmt_replay
      INPUTS "${CMAKE_CURRENT_SOURCE_DIR}/test_mgmt_ingress_wire.py"
             "${CMAKE_CURRENT_SOURCE_DIR}/test_relay_pool_wire.py")
  endif()
endif()

# A real daemon, ordinary local relay and crypto-only disposable peer. No hooks.
add_test(NAME backend_admission_daemon COMMAND ${Python3_EXECUTABLE}
  ${CMAKE_CURRENT_SOURCE_DIR}/test_backend_admission_daemon.py
  $<TARGET_FILE:signetd> $<TARGET_FILE:backend_admission_fixture>)
set_tests_properties(backend_admission_daemon PROPERTIES TIMEOUT 45)
if(COMMAND nostrc_describe_test)
  nostrc_describe_test(backend_admission_daemon OWNER signet TARGETS signetd backend_admission_fixture
    INPUTS "${CMAKE_CURRENT_SOURCE_DIR}/test_backend_admission_daemon.py"
           "${CMAKE_CURRENT_SOURCE_DIR}/backend_admission_fixture.c"
           "${CMAKE_CURRENT_SOURCE_DIR}/test_relay_pool_wire.py")
endif()

set(_signet_fips_fixture "")
set(_signet_fips_targets signetd signetctl backend_admission_fixture)
if(TARGET nostr_nip46_fips)
  add_executable(signet_fips_peer test_nip46_fips.c)
  target_include_directories(signet_fips_peer PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../../nips/nip46/src/fips")
  target_link_libraries(signet_fips_peer PRIVATE signet_core nostr_nip46_fips)
  set(_signet_fips_fixture $<TARGET_FILE:signet_fips_peer>)
  list(APPEND _signet_fips_targets signet_fips_peer)
endif()
add_test(NAME signet_nip46_fips_daemon COMMAND ${Python3_EXECUTABLE}
  "${CMAKE_CURRENT_SOURCE_DIR}/test_nip46_fips_daemon.py"
  $<TARGET_FILE:signetd> $<TARGET_FILE:signetctl>
  $<TARGET_FILE:backend_admission_fixture> ${_signet_fips_fixture})
set_tests_properties(signet_nip46_fips_daemon PROPERTIES TIMEOUT 100)
if(COMMAND nostrc_describe_test)
  nostrc_describe_test(signet_nip46_fips_daemon OWNER signet
    TARGETS ${_signet_fips_targets}
    INPUTS "${CMAKE_CURRENT_SOURCE_DIR}/test_nip46_fips_daemon.py"
           "${CMAKE_CURRENT_SOURCE_DIR}/test_backend_admission_daemon.py"
           "${CMAKE_CURRENT_SOURCE_DIR}/test_relay_pool_wire.py")
endif()

add_test(NAME durable_replay_daemon COMMAND ${Python3_EXECUTABLE}
  ${CMAKE_CURRENT_SOURCE_DIR}/test_durable_replay_daemon.py
  $<TARGET_FILE:signetd> $<TARGET_FILE:backend_admission_fixture>)
set_tests_properties(durable_replay_daemon PROPERTIES TIMEOUT 45)
if(COMMAND nostrc_describe_test)
  nostrc_describe_test(durable_replay_daemon OWNER signet TARGETS signetd backend_admission_fixture
    INPUTS "${CMAKE_CURRENT_SOURCE_DIR}/test_durable_replay_daemon.py"
           "${CMAKE_CURRENT_SOURCE_DIR}/test_backend_admission_daemon.py"
           "${CMAKE_CURRENT_SOURCE_DIR}/test_relay_pool_wire.py")
endif()

add_test(NAME memory_hardening_daemon COMMAND ${Python3_EXECUTABLE}
  ${CMAKE_CURRENT_SOURCE_DIR}/test_memory_hardening_daemon.py $<TARGET_FILE:signetd>)
set_tests_properties(memory_hardening_daemon PROPERTIES TIMEOUT 30)
if(COMMAND nostrc_describe_test)
  nostrc_describe_test(memory_hardening_daemon OWNER signet TARGETS signetd
    INPUTS "${CMAKE_CURRENT_SOURCE_DIR}/test_memory_hardening_daemon.py"
           "${CMAKE_CURRENT_SOURCE_DIR}/../src/memory_hardening.c")
endif()

signet_add_test_executable(lease_prune_fixture)
add_test(NAME lease_prune_daemon COMMAND ${Python3_EXECUTABLE}
  ${CMAKE_CURRENT_SOURCE_DIR}/test_lease_prune_daemon.py
  $<TARGET_FILE:signetd> $<TARGET_FILE:lease_prune_fixture>)
set_tests_properties(lease_prune_daemon PROPERTIES TIMEOUT 45)
if(COMMAND nostrc_describe_test)
  nostrc_describe_test(lease_prune_daemon OWNER signet TARGETS signetd lease_prune_fixture
    INPUTS "${CMAKE_CURRENT_SOURCE_DIR}/test_lease_prune_daemon.py")
endif()

# Run the libnostr loopback regressions against the in-tree WebSocket stack,
# matching the standalone Signet Meson suite.
if(TARGET test_reconnect_same_second)
  add_test(NAME libnostr_queue_overflow COMMAND test_reconnect_same_second overflow)
  add_test(NAME libnostr_rx_backpressure COMMAND test_reconnect_same_second backpressure)
  set_tests_properties(libnostr_queue_overflow libnostr_rx_backpressure PROPERTIES
    TIMEOUT 45 LABELS "libnostr;integration")
  if(COMMAND nostrc_describe_test)
    nostrc_describe_test(libnostr_queue_overflow OWNER libnostr TARGETS test_reconnect_same_second)
    nostrc_describe_test(libnostr_rx_backpressure OWNER libnostr TARGETS test_reconnect_same_second)
  endif()
endif()

# Live subscription continuity after EOSE (nostrc-c8rjw).
signet_add_test_executable(live_sub_fixture)
add_test(NAME live_sub_daemon COMMAND ${Python3_EXECUTABLE}
  ${CMAKE_CURRENT_SOURCE_DIR}/test_live_sub_daemon.py
  $<TARGET_FILE:signetd> $<TARGET_FILE:live_sub_fixture>)
set_tests_properties(live_sub_daemon PROPERTIES TIMEOUT 120)
if(COMMAND nostrc_describe_test)
  nostrc_describe_test(live_sub_daemon OWNER signet TARGETS signetd live_sub_fixture
    INPUTS "${CMAKE_CURRENT_SOURCE_DIR}/test_live_sub_daemon.py")
endif()
# The same proof over more than five minutes against a real Khatru relay. Needs
# a Go toolchain and the pinned modules, so it is an explicit live run.
option(SIGNET_KHATRU_LIVE_TESTS "Run the six-minute Khatru live-subscription test (needs Go)" OFF)
add_test(NAME khatru_live_sub
  COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/integration/test_khatru_live_sub.sh
    $<TARGET_FILE:signetd> $<TARGET_FILE:signetctl>)
set_tests_properties(khatru_live_sub PROPERTIES LABELS "live;manual" TIMEOUT 900)
if (NOT SIGNET_KHATRU_LIVE_TESTS)
  set_tests_properties(khatru_live_sub PROPERTIES DISABLED TRUE)
endif()

# Private HOME/XDG_* and NOSTRC_TEST_ISOLATION for every test above
# (nostrc-wqn0u). Must stay last, after every add_test() in this directory.
if (BUILD_TESTING)
  include(${CMAKE_SOURCE_DIR}/cmake/NostrcTestIsolation.cmake)
  nostrc_isolate_tests(signet-test-homes)
endif()
