# grotto unit tests
# Uses GLib testing framework for consistency with GTK application

cmake_minimum_required(VERSION 3.22)
project(grotto-tests C)
include("${CMAKE_CURRENT_LIST_DIR}/../../../cmake/NostrcSanitizers.cmake")

enable_testing()

# Find dependencies
find_package(PkgConfig REQUIRED)
pkg_check_modules(GLIB REQUIRED IMPORTED_TARGET glib-2.0 gobject-2.0 gio-2.0)
pkg_check_modules(JSON_GLIB REQUIRED IMPORTED_TARGET json-glib-1.0)
pkg_check_modules(SECP256K1 REQUIRED libsecp256k1)

find_package(OpenSSL REQUIRED)

# Find nsync
find_library(NSYNC_LIB nsync REQUIRED)
find_path(NSYNC_INCLUDE_DIR nsync.h REQUIRED)

# Common include directories
set(SIGNER_INCLUDE_DIRS
    ${CMAKE_CURRENT_SOURCE_DIR}/../src
    ${CMAKE_SOURCE_DIR}/nips/nip55l/include
    ${CMAKE_SOURCE_DIR}/nips/nip49/include
    ${CMAKE_SOURCE_DIR}/nips/nip46/include
    ${CMAKE_SOURCE_DIR}/nips/nip44/include
    ${CMAKE_SOURCE_DIR}/nips/nip19/include
    ${CMAKE_SOURCE_DIR}/nips/nip06/include
    ${CMAKE_SOURCE_DIR}/nips/nip04/include
    ${CMAKE_SOURCE_DIR}/libnostr/include
    ${CMAKE_SOURCE_DIR}/nostr-gobject/include
    ${CMAKE_SOURCE_DIR}/libgo/include
    ${NSYNC_INCLUDE_DIR}
    ${SECP256K1_INCLUDE_DIRS}
)

# Common link libraries
set(SIGNER_TEST_LIBS
    PkgConfig::GLIB
    PkgConfig::JSON_GLIB
    OpenSSL::SSL
    OpenSSL::Crypto
    ${SECP256K1_LIBRARIES}
    ${NSYNC_LIB}
    libnostr
    nostr_json
)

# Common link directories for pkg-config libraries
set(SIGNER_TEST_LINK_DIRS
    ${GLIB_LIBRARY_DIRS}
    ${JSON_GLIB_LIBRARY_DIRS}
    ${SECP256K1_LIBRARY_DIRS}
)

# Add NIP libraries if available
if(TARGET nip19)
    list(APPEND SIGNER_TEST_LIBS nip19)
endif()
if(TARGET nip06)
    list(APPEND SIGNER_TEST_LIBS nip06)
endif()
if(TARGET nostr_nip49_core)
    list(APPEND SIGNER_TEST_LIBS nostr_nip49_core)
endif()
if(TARGET nostr_nip49_glib)
    list(APPEND SIGNER_TEST_LIBS nostr_nip49_glib)
endif()
if(TARGET nip04)
    list(APPEND SIGNER_TEST_LIBS nip04)
endif()
if(TARGET nip44)
    list(APPEND SIGNER_TEST_LIBS nip44)
endif()
if(TARGET nostr_nip55l_core)
    list(APPEND SIGNER_TEST_LIBS nostr_nip55l_core)
endif()

# ==============================================================================
# Test: Crypto operations (key generation, signing, verification, NIP-49)
# ==============================================================================
add_executable(test-crypto test-crypto.c)
target_include_directories(test-crypto PRIVATE ${SIGNER_INCLUDE_DIRS})
target_link_libraries(test-crypto PRIVATE ${SIGNER_TEST_LIBS})
target_link_directories(test-crypto PRIVATE ${SIGNER_TEST_LINK_DIRS})
target_compile_features(test-crypto PRIVATE c_std_11)

add_test(NAME signer/crypto COMMAND test-crypto)
set_tests_properties(signer/crypto PROPERTIES
    TIMEOUT 60
    LABELS "signer;crypto;unit"
    ENVIRONMENT "GSETTINGS_SCHEMA_DIR=${CMAKE_BINARY_DIR}/apps/grotto"
)

# ==============================================================================
# Test: Identity/Account store operations
# ==============================================================================
add_executable(test-identity test-identity.c)
target_include_directories(test-identity PRIVATE ${SIGNER_INCLUDE_DIRS})
target_link_libraries(test-identity PRIVATE ${SIGNER_TEST_LIBS})
target_link_directories(test-identity PRIVATE ${SIGNER_TEST_LINK_DIRS})
target_compile_features(test-identity PRIVATE c_std_11)

add_test(NAME signer/identity COMMAND test-identity)
set_tests_properties(signer/identity PROPERTIES
    TIMEOUT 30
    LABELS "signer;identity;unit"
    ENVIRONMENT "GSETTINGS_SCHEMA_DIR=${CMAKE_BINARY_DIR}/apps/grotto"
)

# ==============================================================================
# Test: Session/Settings manager
# ==============================================================================
add_executable(test-session test-session.c)
target_include_directories(test-session PRIVATE ${SIGNER_INCLUDE_DIRS})
target_link_libraries(test-session PRIVATE ${SIGNER_TEST_LIBS})
target_link_directories(test-session PRIVATE ${SIGNER_TEST_LINK_DIRS})
target_compile_features(test-session PRIVATE c_std_11)

add_test(NAME signer/session COMMAND test-session)
set_tests_properties(signer/session PROPERTIES
    TIMEOUT 30
    LABELS "signer;session;unit"
    ENVIRONMENT "GSETTINGS_BACKEND=memory;GSETTINGS_SCHEMA_DIR=${CMAKE_BINARY_DIR}/apps/grotto"
)

# signer/bunker's duplicate MockBunkerService was not production coverage.
# G05 (nostrc-u6v55.6) will register the broad real service suite after its rewrite.

# ==============================================================================
# Test: D-Bus interface integration tests
# Uses tests/common/nostrc-test-bus for isolated session bus testing
# Issue: nostrc-991
# ==============================================================================
add_executable(test-dbus test-dbus.c)
# nostrc-gcu4: a private bus bound to the test's lifetime, never GTestDBus.
include(${CMAKE_CURRENT_LIST_DIR}/../../../cmake/NostrcTestBus.cmake)
target_link_libraries(test-dbus PRIVATE nostrc-test-bus)
target_include_directories(test-dbus PRIVATE ${SIGNER_INCLUDE_DIRS})
target_link_libraries(test-dbus PRIVATE ${SIGNER_TEST_LIBS})
target_link_directories(test-dbus PRIVATE ${SIGNER_TEST_LINK_DIRS})
target_compile_features(test-dbus PRIVATE c_std_11)

add_test(NAME signer/dbus COMMAND test-dbus)
set_tests_properties(signer/dbus PROPERTIES
    TIMEOUT 120
    LABELS "signer;dbus;integration"
    ENVIRONMENT "GSETTINGS_BACKEND=memory;G_DEBUG=fatal-warnings;GSETTINGS_SCHEMA_DIR=${CMAKE_BINARY_DIR}/apps/grotto"
)

# ==============================================================================
# Test: Rate limiter (brute force attack prevention)
# Issue: nostrc-1g1
# ==============================================================================
# W31 R2: one-time move of the pre-rename per-user directories.
add_executable(test-legacy-dirs
    test-legacy-dirs.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/legacy_dirs.c
)
target_include_directories(test-legacy-dirs PRIVATE ${SIGNER_INCLUDE_DIRS})
target_link_libraries(test-legacy-dirs PRIVATE ${SIGNER_TEST_LIBS})
target_link_directories(test-legacy-dirs PRIVATE ${SIGNER_TEST_LINK_DIRS})
target_compile_features(test-legacy-dirs PRIVATE c_std_11)
add_test(NAME signer/legacy-dirs COMMAND test-legacy-dirs)

add_executable(test-rate-limiter
    test-rate-limiter.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/rate-limiter.c
)
target_include_directories(test-rate-limiter PRIVATE ${SIGNER_INCLUDE_DIRS})
target_link_libraries(test-rate-limiter PRIVATE ${SIGNER_TEST_LIBS})
target_link_directories(test-rate-limiter PRIVATE ${SIGNER_TEST_LINK_DIRS})
target_compile_features(test-rate-limiter PRIVATE c_std_11)

add_test(NAME signer/rate-limiter COMMAND test-rate-limiter)
set_tests_properties(signer/rate-limiter PROPERTIES
    TIMEOUT 30
    LABELS "signer;rate-limiter;security;unit"
    ENVIRONMENT "GSETTINGS_SCHEMA_DIR=${CMAKE_BINARY_DIR}/apps/grotto"
)

# ==============================================================================
# Test: UI components (window, dialogs, navigation, form validation)
# Uses GTK test utilities with mock widgets to avoid D-Bus/network dependencies
# ==============================================================================
pkg_check_modules(GTK4 REQUIRED IMPORTED_TARGET gtk4)
pkg_check_modules(ADWAITA REQUIRED IMPORTED_TARGET libadwaita-1)

add_executable(test-ui test-ui.c)
target_include_directories(test-ui PRIVATE ${SIGNER_INCLUDE_DIRS} ${CMAKE_SOURCE_DIR}/tests/common)
target_link_libraries(test-ui PRIVATE
    ${SIGNER_TEST_LIBS}
    PkgConfig::GTK4
    PkgConfig::ADWAITA
)
target_link_directories(test-ui PRIVATE ${SIGNER_TEST_LINK_DIRS})
target_compile_features(test-ui PRIVATE c_std_11)

add_test(NAME signer/ui COMMAND test-ui)
# On macOS there is no x11 backend; use the native backend instead.
if(APPLE)
    # Keep the test enabled on Apple, but force its built-in headless skip path in
    # environments where the Quartz backend cannot safely create/present windows.
    set(_UI_TEST_ENV "GSETTINGS_BACKEND=memory;GSETTINGS_SCHEMA_DIR=${CMAKE_BINARY_DIR}/apps/grotto;GTK_A11Y=none;GNOSTR_SKIP_UI_TESTS=1")
else()
    # A real test ATContext owns relation values; `none` leaks GTK 4.14's
    # mnemonic-label lists and skips the accessible object model entirely.
    set(_UI_TEST_ENV "GDK_BACKEND=x11;GSETTINGS_BACKEND=memory;GSETTINGS_SCHEMA_DIR=${CMAKE_BINARY_DIR}/apps/grotto;GTK_A11Y=test")
endif()
set_tests_properties(signer/ui PROPERTIES
    TIMEOUT 180
    LABELS "signer;ui;unit"
    ENVIRONMENT "${_UI_TEST_ENV}"
)

# ==============================================================================
# Test: approval dialog (nostrc-n98j) - the real approval_dialog.c and its
# template against stubbed store/session/keyboard-nav: the decision callback
# fires exactly once, and accounts_store_list() entries are freed only by the
# array. Same display requirements and skip policy as signer/ui.
# ==============================================================================
set(_APPROVAL_GRESOURCE_XML ${CMAKE_CURRENT_SOURCE_DIR}/approval-dialog.gresource.xml)
set(_APPROVAL_GRESOURCE_C ${CMAKE_CURRENT_BINARY_DIR}/approval-dialog-resources.c)
add_custom_command(
    OUTPUT ${_APPROVAL_GRESOURCE_C}
    COMMAND glib-compile-resources --target=${_APPROVAL_GRESOURCE_C} --generate-source
            --sourcedir=${CMAKE_CURRENT_SOURCE_DIR}/../data ${_APPROVAL_GRESOURCE_XML}
    DEPENDS ${_APPROVAL_GRESOURCE_XML} ${CMAKE_CURRENT_SOURCE_DIR}/../data/ui/approval-dialog.ui
    VERBATIM)

add_executable(test-approval-dialog
    test-approval-dialog.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/ui/approval_dialog.c
    ${_APPROVAL_GRESOURCE_C}
)
target_include_directories(test-approval-dialog PRIVATE ${SIGNER_INCLUDE_DIRS} ${CMAKE_SOURCE_DIR}/tests/common)
target_link_libraries(test-approval-dialog PRIVATE PkgConfig::GTK4 PkgConfig::ADWAITA PkgConfig::GLIB PkgConfig::JSON_GLIB libnostr nostr_json nip19)
target_compile_features(test-approval-dialog PRIVATE c_std_11)

add_test(NAME signer/approval-dialog COMMAND test-approval-dialog)
set_tests_properties(signer/approval-dialog PROPERTIES
    TIMEOUT 60
    LABELS "signer;ui;unit"
    ENVIRONMENT "${_UI_TEST_ENV}"
)

# ==============================================================================
# Test: Secure memory management
# Issue: nostrc-ycd
# ==============================================================================
add_executable(test-secure-mem
    test-secure-mem.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/secure-mem.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/secure-memory.c
)
target_include_directories(test-secure-mem PRIVATE ${SIGNER_INCLUDE_DIRS})
target_link_libraries(test-secure-mem PRIVATE ${SIGNER_TEST_LIBS})
target_link_directories(test-secure-mem PRIVATE ${SIGNER_TEST_LINK_DIRS})
target_compile_features(test-secure-mem PRIVATE c_std_11)
if(SODIUM_FOUND)
    target_link_libraries(test-secure-mem PRIVATE PkgConfig::SODIUM)
    target_compile_definitions(test-secure-mem PRIVATE GNOSTR_HAVE_SODIUM=1)
endif()

add_test(NAME signer/secure-mem COMMAND test-secure-mem)
set_tests_properties(signer/secure-mem PROPERTIES
    TIMEOUT 30
    LABELS "signer;secure-mem;security;unit"
    ENVIRONMENT "GSETTINGS_SCHEMA_DIR=${CMAKE_BINARY_DIR}/apps/grotto"
)

# ==============================================================================
# Test: native camera frame path (OC-8), without camera hardware or a relay.
if(GST_FOUND AND ZBAR_FOUND AND QRENCODE_FOUND)
  add_executable(test-qr-scanner test-qr-scanner.c ../src/qr-scanner.c ../src/qr-code.c ../src/pairing_uri.c)
  target_include_directories(test-qr-scanner PRIVATE ${SIGNER_INCLUDE_DIRS} ${CMAKE_SOURCE_DIR}/tests/common)
  target_compile_definitions(test-qr-scanner PRIVATE HAVE_GSTREAMER=1 HAVE_ZBAR=1 HAVE_QRENCODE=1 GROTTO_QR_TESTING=1)
  target_link_libraries(test-qr-scanner PRIVATE ${SIGNER_TEST_LIBS} PkgConfig::GTK4 PkgConfig::GST PkgConfig::ZBAR PkgConfig::QRENCODE nostr_nip46_core)
  add_test(NAME signer/qr-scanner COMMAND test-qr-scanner)
  set_tests_properties(signer/qr-scanner PROPERTIES TIMEOUT 30 SKIP_RETURN_CODE 77 LABELS "signer;ui;camera" ENVIRONMENT "${_UI_TEST_ENV}")
endif()

# ==============================================================================
# Test: Signer Core functionality (key generation, signing, NIP-44, event workflow)
# Comprehensive tests for core cryptographic and signing operations
# Issue: nostrc-ddh
# ==============================================================================
add_executable(test-signer-core test-signer-core.c)
target_include_directories(test-signer-core PRIVATE
    ${SIGNER_INCLUDE_DIRS}
    ${CMAKE_SOURCE_DIR}/nips/nip44/include
)
target_link_libraries(test-signer-core PRIVATE ${SIGNER_TEST_LIBS})
# Link NIP-44 library for encryption tests
if(TARGET nostr_nip44_core)
    target_link_libraries(test-signer-core PRIVATE nostr_nip44_core)
endif()
target_link_directories(test-signer-core PRIVATE ${SIGNER_TEST_LINK_DIRS})
target_compile_features(test-signer-core PRIVATE c_std_11)

add_test(NAME signer/signer-core COMMAND test-signer-core)
set_tests_properties(signer/signer-core PROPERTIES
    TIMEOUT 120
    LABELS "signer;core;crypto;signing;nip44;unit"
    ENVIRONMENT "GSETTINGS_SCHEMA_DIR=${CMAKE_BINARY_DIR}/apps/grotto"
)

# ==============================================================================
# All signer tests target (convenience)
# ==============================================================================
add_custom_target(signer-tests
    DEPENDS test-crypto test-identity test-session test-dbus test-rate-limiter test-ui test-approval-dialog test-secure-mem test-signer-core
    COMMENT "Building all grotto tests"
)

# ==============================================================================
# Camera fixture is part of the same convenience build on supported GUI builds.
if(TARGET test-qr-scanner)
  add_dependencies(signer-tests test-qr-scanner)
endif()

# Fuzz Testing Targets (optional, requires Clang and -DBUILD_FUZZ_TARGETS=ON)
# Issue: nostrc-p7f6
# ==============================================================================
add_subdirectory(fuzz)

# ==============================================================================
# Test: the profile guard (nostrc-wqn0u) - under test the real secret store,
# start-up and AccountsStore code refuse the owner's profile and key stores.
# ==============================================================================
if(TARGET grotto_bunker_core)
    add_executable(test-profile-guard test-profile-guard.c)
    target_include_directories(test-profile-guard PRIVATE
        ${SIGNER_INCLUDE_DIRS} ${CMAKE_SOURCE_DIR}/tests/common)
    target_link_libraries(test-profile-guard PRIVATE grotto_bunker_core ${SIGNER_TEST_LIBS})
    target_link_directories(test-profile-guard PRIVATE ${SIGNER_TEST_LINK_DIRS})
    target_compile_features(test-profile-guard PRIVATE c_std_11)
    target_compile_options(test-profile-guard PRIVATE -Wall -Wextra -Werror)
    add_test(NAME signer/profile-guard COMMAND test-profile-guard)
    set_tests_properties(signer/profile-guard PROPERTIES
        TIMEOUT 60
        LABELS "signer;security;unit")
endif()

# G05: real lifecycle/custody/configuration service coverage.
if(UNIX AND TARGET grotto_bunker_core)
    pkg_check_modules(G00_SOUP REQUIRED IMPORTED_TARGET libsoup-3.0)
    add_executable(test-bunker-startup test-bunker.c bunker_test_relay.c)
    target_link_libraries(test-bunker-startup PRIVATE grotto_bunker_core PkgConfig::G00_SOUP)
    target_compile_features(test-bunker-startup PRIVATE c_std_11)
    target_compile_options(test-bunker-startup PRIVATE -Wall -Wextra -Werror)
    add_dependencies(test-bunker-startup grotto-schemas)
    add_dependencies(signer-tests test-bunker-startup)
    add_test(NAME signer/bunker-startup COMMAND test-bunker-startup)
    add_test(NAME signer/bunker COMMAND test-bunker-startup)
    set_tests_properties(signer/bunker-startup signer/bunker PROPERTIES
        TIMEOUT 30 LABELS "signer;bunker;nip46;unit"
        ENVIRONMENT "GSETTINGS_BACKEND=memory;GSETTINGS_SCHEMA_DIR=${CMAKE_BINARY_DIR}/apps/grotto")
endif()

# G00 baseline: the real daemon over a signature-validating loopback relay.
if(UNIX AND TARGET grotto-daemon AND TARGET nostr_nip46_core)
    find_program(G00_GLIB_COMPILE_SCHEMAS glib-compile-schemas REQUIRED)
    pkg_check_modules(G00_SOUP REQUIRED IMPORTED_TARGET libsoup-3.0)
    add_executable(test-bunker-e2e test-bunker-e2e.c bunker_test_relay.c
        ../src/grotto-connection-link.c)
    target_include_directories(test-bunker-e2e PRIVATE ${SIGNER_INCLUDE_DIRS}
        ${CMAKE_SOURCE_DIR}/apps/grotto/daemon ${CMAKE_SOURCE_DIR}/nips/nip55l/src/glib)
    target_link_libraries(test-bunker-e2e PRIVATE
        ${SIGNER_TEST_LIBS} nostr_nip46_core nostr_nip55l_core grotto_control_core PkgConfig::G00_SOUP nostrc-test-bus grotto-panels GrottoPanels::ControlClient)
    target_link_directories(test-bunker-e2e PRIVATE ${SIGNER_TEST_LINK_DIRS})
    target_compile_features(test-bunker-e2e PRIVATE c_std_11)
    target_compile_options(test-bunker-e2e PRIVATE -Wall -Wextra -Werror)
    add_dependencies(test-bunker-e2e grotto-daemon grotto-schemas)
    add_dependencies(signer-tests test-bunker-e2e)
    add_test(NAME signer/bunker-e2e COMMAND test-bunker-e2e
        $<TARGET_FILE:grotto-daemon>
        ${CMAKE_CURRENT_SOURCE_DIR}/../data/org.nostr.Grotto.gschema.xml
        ${G00_GLIB_COMPILE_SCHEMAS})
    add_test(NAME signer/remote-signing COMMAND test-bunker-e2e
        $<TARGET_FILE:grotto-daemon>
        ${CMAKE_CURRENT_SOURCE_DIR}/../data/org.nostr.Grotto.gschema.xml
        ${G00_GLIB_COMPILE_SCHEMAS} --remote-signing)
    add_test(NAME signer/bunker-headless COMMAND test-bunker-e2e
        $<TARGET_FILE:grotto-daemon>
        ${CMAKE_CURRENT_SOURCE_DIR}/../data/org.nostr.Grotto.gschema.xml
        ${G00_GLIB_COMPILE_SCHEMAS} --headless)
    # G05: normal success, no inverted nonfunctional baseline.
    set_tests_properties(signer/bunker-e2e signer/bunker-headless signer/remote-signing PROPERTIES
        TIMEOUT 60 SKIP_RETURN_CODE 77 LABELS "signer;bunker;nip46;integration")
endif()

# G04: real Control1 dispatcher, shared gate/evaluator, private message bus.
if (TARGET nostr_nip55l_service)
  get_target_property(_nip55l_definitions nostr_nip55l_service COMPILE_DEFINITIONS)
endif()

# W4: same real daemon and private relay in both build modes. Unlike older
# fixtures, this uses the real libsecret backend and a disposable Secret Service.
if(UNIX AND TARGET grotto-daemon AND TARGET PkgConfig::LIBSECRET AND
    NIP55L_SECRET_BACKEND STREQUAL "libsecret" AND "NIP55L_TEST_TRUST_ENV=1" IN_LIST _nip55l_definitions)
  add_executable(test-bunker-fips test-bunker-fips.c bunker_test_relay.c)
  target_include_directories(test-bunker-fips PRIVATE ${CMAKE_SOURCE_DIR}/libnostr/include
      ${CMAKE_SOURCE_DIR}/tests/common)
  target_compile_features(test-bunker-fips PRIVATE c_std_11)
  target_link_libraries(test-bunker-fips PRIVATE PkgConfig::LIBSECRET PkgConfig::G00_SOUP
      PkgConfig::JSON_GLIB nostrc-test-bus libnostr)
  if(APPLE)
    target_link_libraries(test-bunker-fips PRIVATE ${SECURITY_FRAMEWORK} ${COREFOUNDATION_FRAMEWORK})
  endif()
  if(BUILD_NIP46_FIPS)
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
      add_library(grotto-bunker-fips-faults MODULE bunker_fips_faults.c)
      target_link_libraries(grotto-bunker-fips-faults PRIVATE PkgConfig::GLIB fipsnode ${CMAKE_DL_LIBS})
      target_compile_definitions(test-bunker-fips PRIVATE GROTTO_TEST_FIPS_FAULTS=1)
      add_dependencies(test-bunker-fips grotto-bunker-fips-faults)
      set(_fips_fixture_env "GROTTO_W4_FAULTS=$<TARGET_FILE:grotto-bunker-fips-faults>")
    endif()
    target_compile_definitions(test-bunker-fips PRIVATE GROTTO_TEST_FIPS=1)
    target_include_directories(test-bunker-fips PRIVATE ${CMAKE_SOURCE_DIR}/nips/nip46/src/fips)
    target_link_libraries(test-bunker-fips PRIVATE nostr_nip46_fips nip19)
  endif()
  add_dependencies(test-bunker-fips grotto-daemon grotto-schemas)
  add_dependencies(signer-tests test-bunker-fips)
  add_test(NAME signer/bunker-fips COMMAND test-bunker-fips
      $<TARGET_FILE:grotto-daemon> ${CMAKE_BINARY_DIR}/apps/grotto)
  set_tests_properties(signer/bunker-fips PROPERTIES TIMEOUT 225 SKIP_RETURN_CODE 77
      LABELS "signer;bunker;nip46;integration")
  set(_fips_fixture_tests signer/bunker-fips)
  if(BUILD_NIP46_FIPS)
    set(_fips_cases bad-key-symlink bad-key-owner bad-key-group bad-key-world bad-key-size bad-key-format disabled restart pending-stop)
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
      list(APPEND _fips_cases startup-stop name-loss)
      get_target_property(_gobject_type nostr_gobject TYPE)
      if(_gobject_type STREQUAL "SHARED_LIBRARY")
        list(APPEND _fips_cases relay-failure)
      endif()
    endif()
    foreach(case IN LISTS _fips_cases)
      add_test(NAME signer/bunker-fips-${case} COMMAND test-bunker-fips
          $<TARGET_FILE:grotto-daemon> ${CMAKE_BINARY_DIR}/apps/grotto --${case})
      list(APPEND _fips_fixture_tests signer/bunker-fips-${case})
      set_tests_properties(signer/bunker-fips-${case} PROPERTIES TIMEOUT 40 SKIP_RETURN_CODE 77
          LABELS "signer;bunker;nip46;integration")
    endforeach()
    if(_fips_fixture_env)
      set_property(TEST ${_fips_fixture_tests} APPEND PROPERTY ENVIRONMENT "${_fips_fixture_env}")
    endif()
  endif()
  if(COMMAND nostrc_describe_test)
    foreach(name IN LISTS _fips_fixture_tests)
      if(TEST ${name})
        nostrc_describe_test(${name} OWNER grotto.daemon
            INPUTS "${CMAKE_CURRENT_SOURCE_DIR}/test-bunker-fips.c"
                "${CMAKE_CURRENT_SOURCE_DIR}/bunker_test_relay.c"
                "${CMAKE_CURRENT_SOURCE_DIR}/bunker_test_relay.h"
                "${CMAKE_CURRENT_SOURCE_DIR}/bunker_fips_faults.c")
      endif()
    endforeach()
  endif()
endif()
if (TARGET grotto_control_core AND "NIP55L_TEST_TRUST_ENV=1" IN_LIST _nip55l_definitions)
  add_executable(test-control-untrusted test-control-untrusted.c)
  target_link_libraries(test-control-untrusted PRIVATE PkgConfig::GLIB)
  foreach(suite clients activity)
    add_executable(test-${suite} test-${suite}.c)
    target_include_directories(test-${suite} PRIVATE ${CMAKE_SOURCE_DIR}
      ${CMAKE_SOURCE_DIR}/nips/nip55l/src/glib)
    target_compile_definitions(test-${suite} PRIVATE NIP55L_TEST_TRUST_ENV
      CONTROL_UNTRUSTED_BIN="$<TARGET_FILE:test-control-untrusted>"
      GROTTO_DAEMON_BIN="$<TARGET_FILE:grotto-daemon>")
    target_link_libraries(test-${suite} PRIVATE grotto_control_core nostrc-test-bus)
    if (TARGET nostr_nip49_glib)
      target_compile_definitions(test-${suite} PRIVATE GROTTO_HAVE_NIP49_EXPORT=1)
      target_link_libraries(test-${suite} PRIVATE nostr_nip49_glib)
    endif()
    add_dependencies(test-${suite} test-control-untrusted grotto-daemon)
    add_test(NAME signer/${suite} COMMAND test-${suite})
    set_tests_properties(signer/${suite} PROPERTIES
      TIMEOUT 120 SKIP_RETURN_CODE 77 LABELS "signer;control;integration"
      ENVIRONMENT "GSETTINGS_SCHEMA_DIR=${CMAKE_BINARY_DIR}/apps/grotto;GSETTINGS_BACKEND=memory")
  endforeach()
  add_dependencies(signer-tests test-clients test-activity)
endif()

# Real management templates and startup/actions, not test-only lookalikes.
get_target_property(_g07_gui_sources grotto SOURCES)
list(REMOVE_ITEM _g07_gui_sources "${APP_GRESOURCE_C}")
add_library(grotto_app_test_core STATIC ${_g07_gui_sources})
target_include_directories(grotto_app_test_core PRIVATE $<TARGET_PROPERTY:grotto,INCLUDE_DIRECTORIES>)
target_compile_definitions(grotto_app_test_core PRIVATE GROTTO_APP_NO_MAIN=1
  $<TARGET_PROPERTY:grotto,COMPILE_DEFINITIONS>)
target_link_directories(grotto_app_test_core PUBLIC $<TARGET_PROPERTY:grotto,LINK_DIRECTORIES>)
target_link_libraries(grotto_app_test_core PUBLIC $<TARGET_PROPERTY:grotto,LINK_LIBRARIES>)

# G07: production controller and dialog, with I/O mocked only at the bus.
add_library(grotto_approval_test_core STATIC
  ../src/approval-controller.c ../src/ui/approval_dialog.c)
target_include_directories(grotto_approval_test_core PUBLIC ${SIGNER_INCLUDE_DIRS})
target_link_libraries(grotto_approval_test_core PUBLIC GrottoPanels::Panels PkgConfig::GTK4 PkgConfig::ADWAITA PkgConfig::GLIB PkgConfig::JSON_GLIB libnostr nostr_json nip19)
target_compile_options(grotto_approval_test_core PRIVATE -Wall -Wextra -Werror)
add_executable(test-approval-controller test-approval-controller.c ${_APPROVAL_GRESOURCE_C})
add_dependencies(test-approval-controller grotto-schemas)
target_link_libraries(test-approval-controller PRIVATE grotto_approval_test_core nostrc-test-bus)
get_filename_component(_approval_fixture_bin
  "${CMAKE_CURRENT_SOURCE_DIR}/../../../gnome/grotto-panels/tests/fixtures/bin" REALPATH)
target_compile_definitions(test-approval-controller PRIVATE
  GROTTO_TEST_FIXTURE_BIN="${_approval_fixture_bin}")
add_test(NAME signer/approval-controller COMMAND test-approval-controller)
set_tests_properties(signer/approval-controller PROPERTIES TIMEOUT 90 LABELS "signer;unit"
  ENVIRONMENT "${_UI_TEST_ENV};PATH=${_approval_fixture_bin}:$ENV{PATH};XDG_DATA_DIRS=${CMAKE_CURRENT_SOURCE_DIR}/../../../gnome/grotto-panels/tests/fixtures:/usr/local/share:/usr/share")
add_dependencies(signer-tests test-approval-controller)
if (TARGET grotto-daemon AND "NIP55L_TEST_TRUST_ENV=1" IN_LIST _nip55l_definitions)
  if(NOT APPLE)
    set(_g07_integration_resource "${APP_GRESOURCE_C}")
  else()
    set(_g07_integration_resource "${_APPROVAL_GRESOURCE_C}")
  endif()
  add_executable(test-approval-integration test-approval-integration.c ${_g07_integration_resource})
  if(NOT APPLE)
    target_link_libraries(test-approval-integration PRIVATE grotto_app_test_core)
  endif()
  target_link_libraries(test-approval-integration PRIVATE grotto_approval_test_core nostrc-test-bus ${SIGNER_TEST_LIBS})
  target_link_directories(test-approval-integration PRIVATE ${SIGNER_TEST_LINK_DIRS})
  add_dependencies(test-approval-integration grotto-daemon grotto-schemas test-control-untrusted)
  target_compile_definitions(test-approval-integration PRIVATE
    MANAGER_LABEL_BIN="$<TARGET_FILE:test-control-untrusted>")
  add_test(NAME signer/approval-integration COMMAND test-approval-integration $<TARGET_FILE:grotto-daemon>)
  set_tests_properties(signer/approval-integration PROPERTIES TIMEOUT 90 SKIP_RETURN_CODE 77 LABELS "signer;integration"
    ENVIRONMENT "${_UI_TEST_ENV}")
  add_dependencies(signer-tests test-approval-integration)
  add_executable(test-permission-repeat test-permission-repeat.c ${_APPROVAL_GRESOURCE_C})
  target_link_libraries(test-permission-repeat PRIVATE grotto_approval_test_core nostrc-test-bus ${SIGNER_TEST_LIBS})
  target_link_directories(test-permission-repeat PRIVATE ${SIGNER_TEST_LINK_DIRS})
  add_dependencies(test-permission-repeat grotto-daemon grotto-schemas test_nip55l_dbus_contract)
  add_test(NAME signer/permission-repeat COMMAND test-permission-repeat $<TARGET_FILE:grotto-daemon> $<TARGET_FILE:test_nip55l_dbus_contract>)
  set_tests_properties(signer/permission-repeat PROPERTIES TIMEOUT 90 SKIP_RETURN_CODE 77 LABELS "signer;integration;security" ENVIRONMENT "${_UI_TEST_ENV}")
  add_dependencies(signer-tests test-permission-repeat)
  if(BUILD_GROUNDHOG)
    set(_room_schemas "${CMAKE_CURRENT_BINARY_DIR}/room-schemas")
    add_custom_command(OUTPUT "${_room_schemas}/gschemas.compiled"
      COMMAND ${CMAKE_COMMAND} -E make_directory "${_room_schemas}"
      COMMAND ${CMAKE_COMMAND} -E copy "${CMAKE_SOURCE_DIR}/gnome/groundhog/data/org.nostr.Groundhog.gschema.xml" "${_room_schemas}"
      COMMAND ${CMAKE_COMMAND} -E copy "${CMAKE_CURRENT_SOURCE_DIR}/../data/org.nostr.Grotto.gschema.xml" "${_room_schemas}"
      COMMAND ${GLIB_COMPILE_SCHEMAS} --strict "${_room_schemas}"
      DEPENDS "${CMAKE_SOURCE_DIR}/gnome/groundhog/data/org.nostr.Groundhog.gschema.xml"
              "${CMAKE_CURRENT_SOURCE_DIR}/../data/org.nostr.Grotto.gschema.xml" VERBATIM)
    add_custom_target(room-flow-schemas DEPENDS "${_room_schemas}/gschemas.compiled")
    add_executable(test-room-flow test-room-flow.c ${_APPROVAL_GRESOURCE_C}
      "${CMAKE_SOURCE_DIR}/gnome/groundhog/src/app/gh-nip17-envelope.c"
      "${CMAKE_SOURCE_DIR}/gnome/groundhog/src/app/gh-nip17-inbox.c"
      "${CMAKE_SOURCE_DIR}/gnome/groundhog/src/app/gh-nip17-file.c")
      target_link_libraries(test-room-flow PRIVATE grotto_approval_test_core groundhog-account
        groundhog-emoji-codec nostrc-test-bus nostr_nip17_core nostr_nip59_core ${SIGNER_TEST_LIBS})
    target_link_directories(test-room-flow PRIVATE ${SIGNER_TEST_LINK_DIRS})
    target_compile_options(test-room-flow PRIVATE -Wall -Wextra -Werror)
    add_dependencies(test-room-flow grotto-daemon room-flow-schemas)
    add_test(NAME signer/room-flow COMMAND test-room-flow $<TARGET_FILE:grotto-daemon>)
    set_tests_properties(signer/room-flow PROPERTIES TIMEOUT 60 SKIP_RETURN_CODE 77 LABELS "signer;integration"
      ENVIRONMENT "GSETTINGS_SCHEMA_DIR=${_room_schemas};GSETTINGS_BACKEND=memory;NOSTRC_TEST_ISOLATION=1;G_DEBUG=fatal-warnings;GDK_BACKEND=x11;GTK_A11Y=test")
    add_dependencies(signer-tests test-room-flow)
  endif()
endif()

include(identity-tests.cmake)
add_executable(test-panel-inbox-model test-panel-inbox-model.c ../src/home-model.c)
target_include_directories(test-panel-inbox-model PRIVATE ${SIGNER_INCLUDE_DIRS} ${CMAKE_SOURCE_DIR})
target_link_libraries(test-panel-inbox-model PRIVATE PkgConfig::GLIB nostrc-test-bus grotto-panels GrottoPanels::ControlClient)
target_compile_options(test-panel-inbox-model PRIVATE -Wall -Wextra -Werror)
add_test(NAME signer/panel-inbox-model COMMAND test-panel-inbox-model)
set_tests_properties(signer/panel-inbox-model PROPERTIES TIMEOUT 90 LABELS "signer;unit;panels;inbox" ENVIRONMENT "GSETTINGS_BACKEND=memory")
add_executable(test-ui-layout test-ui-layout.c test-dialog-sizing.c bunker_test_relay.c ${APP_GRESOURCE_C})
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  find_program(GROTTO_TEST_XDOTOOL xdotool REQUIRED)
  target_compile_definitions(test-ui-layout PRIVATE GROTTO_TEST_XDOTOOL="${GROTTO_TEST_XDOTOOL}")
endif()
target_include_directories(test-ui-layout PRIVATE ${SIGNER_INCLUDE_DIRS} ${CMAKE_SOURCE_DIR})
target_link_libraries(test-ui-layout PRIVATE grotto_app_test_core nostrc-test-bus)
target_compile_definitions(test-ui-layout PRIVATE
  G10_CONTROL_XML="${CMAKE_CURRENT_SOURCE_DIR}/../../../gnome/grotto-panels/data/org.nostr.Grotto.Control1.xml"
  G10_ICON_DIR="${CMAKE_CURRENT_SOURCE_DIR}/../data/icons"
  G10_SCREENSHOT_DIR="${CMAKE_BINARY_DIR}/screenshots"
  G10_TEST_LOCALE_DIR="${CMAKE_CURRENT_BINARY_DIR}/test-locales")
find_program(G10_MSGFMT msgfmt REQUIRED)
set(_g10_spanish_mo "${CMAKE_CURRENT_BINARY_DIR}/test-locales/es/LC_MESSAGES/grotto.mo")
add_custom_command(OUTPUT ${_g10_spanish_mo}
  COMMAND ${CMAKE_COMMAND} -E make_directory "${CMAKE_CURRENT_BINARY_DIR}/test-locales/es/LC_MESSAGES"
  COMMAND ${G10_MSGFMT} --check --output-file=${_g10_spanish_mo} ${CMAKE_CURRENT_SOURCE_DIR}/../po/es.po
  DEPENDS ../po/es.po VERBATIM)
set(_g10_panel_spanish_mo "${CMAKE_CURRENT_BINARY_DIR}/test-locales/es/LC_MESSAGES/grotto-panels.mo")
add_custom_command(OUTPUT ${_g10_panel_spanish_mo}
  COMMAND ${CMAKE_COMMAND} -E make_directory "${CMAKE_CURRENT_BINARY_DIR}/test-locales/es/LC_MESSAGES"
  COMMAND ${G10_MSGFMT} --check --output-file=${_g10_panel_spanish_mo} ${CMAKE_SOURCE_DIR}/gnome/grotto-panels/po/es.po
  DEPENDS ${CMAKE_SOURCE_DIR}/gnome/grotto-panels/po/es.po VERBATIM)
add_custom_target(grotto_test_locales DEPENDS ${_g10_spanish_mo} ${_g10_panel_spanish_mo})
add_dependencies(test-ui-layout grotto_test_locales)
add_dependencies(test-ui-layout grotto-schemas grotto_resources)
add_test(NAME signer/ui-layout COMMAND test-ui-layout)
# These cases drive the shared X11 keyboard, pointer and focus via xdotool.
# A competing window on the same display can steal input from any of them.
set_tests_properties(signer/ui-layout PROPERTIES RUN_SERIAL TRUE TIMEOUT 120 SKIP_RETURN_CODE 77 LABELS "signer;ui;panels"
  ENVIRONMENT "${_UI_TEST_ENV};GSETTINGS_SCHEMA_DIR=${CMAKE_CURRENT_BINARY_DIR}/..;GSETTINGS_BACKEND=memory;ADW_DISABLE_PORTAL=1")
add_test(NAME signer/dialog-sizing COMMAND test-ui-layout)
set_tests_properties(signer/dialog-sizing PROPERTIES RUN_SERIAL TRUE TIMEOUT 120 LABELS "signer;ui;panels"
  ENVIRONMENT "${_UI_TEST_ENV};GROTTO_TEST_DIALOG_SIZING=1;GSETTINGS_SCHEMA_DIR=${CMAKE_CURRENT_BINARY_DIR}/..;GSETTINGS_BACKEND=memory;ADW_DISABLE_PORTAL=1")
# GTK's test-only AT context supports property assertions without an AT-SPI bus.
add_test(NAME signer/ui-accessibility COMMAND test-ui-layout)
set_tests_properties(signer/ui-accessibility PROPERTIES RUN_SERIAL TRUE TIMEOUT 120 SKIP_RETURN_CODE 77 LABELS "signer;ui;i18n;a11y"
  ENVIRONMENT "${_UI_TEST_ENV};GTK_A11Y=test;G10_TEST_LANGUAGE=es;GSETTINGS_SCHEMA_DIR=${CMAKE_CURRENT_BINARY_DIR}/..;GSETTINGS_BACKEND=memory;ADW_DISABLE_PORTAL=1")
add_dependencies(signer-tests test-panel-inbox-model test-ui-layout)
# G08: real background state machine, fake portal only on the private bus.
if(UNIX)
  add_library(grotto_background_test_core STATIC ../src/background.c)
  target_include_directories(grotto_background_test_core PUBLIC ${SIGNER_INCLUDE_DIRS})
  target_link_libraries(grotto_background_test_core PUBLIC PkgConfig::GLIB)
  target_compile_definitions(grotto_background_test_core PRIVATE
    g_application_hold=g08_test_hold g_application_release=g08_test_release
    GROTTO_AUTOSTART_TEMPLATE="${CMAKE_BINARY_DIR}/apps/grotto/org.nostr.Grotto-autostart.desktop"
    GROTTO_EXECUTABLE="${CMAKE_INSTALL_FULL_BINDIR}/grotto")
  target_compile_options(grotto_background_test_core PRIVATE -Wall -Wextra -Werror)
  add_executable(test-background test-background.c)
  target_link_libraries(test-background PRIVATE grotto_background_test_core nostrc-test-bus)
  target_compile_definitions(test-background PRIVATE
    G08_EXECUTABLE="${CMAKE_INSTALL_FULL_BINDIR}/grotto"
    G08_TEMPLATE="${CMAKE_BINARY_DIR}/apps/grotto/org.nostr.Grotto-autostart.desktop")
  target_compile_options(test-background PRIVATE -Wall -Wextra -Werror)
  add_dependencies(test-background grotto-schemas)
  add_dependencies(signer-tests test-background)
  add_test(NAME signer/background COMMAND test-background)
  set_tests_properties(signer/background PROPERTIES TIMEOUT 60 SKIP_RETURN_CODE 77
    LABELS "signer;unit;background"
    ENVIRONMENT "GSETTINGS_BACKEND=memory;GSETTINGS_SCHEMA_DIR=${CMAKE_BINARY_DIR}/apps/grotto")
endif()
set(_g08_desktop_worker)
if(TARGET grotto_app_test_core AND NOT APPLE)
  add_executable(test-desktop-activation test-desktop-activation.c ${APP_GRESOURCE_C})
  target_include_directories(test-desktop-activation PRIVATE ${SIGNER_INCLUDE_DIRS})
  target_link_libraries(test-desktop-activation PRIVATE grotto_app_test_core nostrc-test-bus)
  target_compile_options(test-desktop-activation PRIVATE -Wall -Wextra -Werror)
  add_dependencies(test-desktop-activation grotto-schemas)
  add_dependencies(signer-tests test-desktop-activation)
  set(_g08_desktop_worker $<TARGET_FILE:test-desktop-activation>)
endif()
find_package(Python3 REQUIRED COMPONENTS Interpreter)
add_dependencies(signer-tests ${APP_SIGNER_BIN})
add_test(NAME signer/version COMMAND ${Python3_EXECUTABLE}
  ${CMAKE_CURRENT_SOURCE_DIR}/test-version.py $<TARGET_FILE:${APP_SIGNER_BIN}> ${GROTTO_VERSION_FULL})
set_tests_properties(signer/version PROPERTIES TIMEOUT 10 LABELS "signer;packaging;unit")
add_test(NAME signer/dialog-sizing-static COMMAND ${Python3_EXECUTABLE}
  ${CMAKE_CURRENT_SOURCE_DIR}/test-dialog-sizing.py ${CMAKE_SOURCE_DIR})
set_tests_properties(signer/dialog-sizing-static PROPERTIES TIMEOUT 30 LABELS "signer;ui;static")
if(GROTTO_HAS_PINNED_BLUEPRINT_COMPILER)
  add_test(NAME signer/blueprint-drift COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test-blueprint-drift.py ${CMAKE_CURRENT_SOURCE_DIR}/.. ${BLUEPRINT_COMPILER})
  set_tests_properties(signer/blueprint-drift PROPERTIES TIMEOUT 90 LABELS "signer;ui;blueprint")
endif()
add_test(NAME signer/desktop-contract COMMAND ${Python3_EXECUTABLE}
  ${CMAKE_CURRENT_SOURCE_DIR}/test-desktop-contract.py ${CMAKE_SOURCE_DIR} ${CMAKE_BINARY_DIR} ${_g08_desktop_worker})
set_tests_properties(signer/desktop-contract PROPERTIES TIMEOUT 90 LABELS "signer;desktop;unit"
  ENVIRONMENT "${_UI_TEST_ENV}")

if(UNIX)
  add_executable(test-session-lock test-session-lock.c)
  target_include_directories(test-session-lock PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../daemon
    ${CMAKE_SOURCE_DIR}/nips/nip55l/src/glib)
  target_link_libraries(test-session-lock PRIVATE grotto_control_core nostrc-test-bus)
  target_compile_options(test-session-lock PRIVATE -Wall -Wextra -Werror)
  add_dependencies(test-session-lock grotto-schemas)
  add_dependencies(signer-tests test-session-lock)
  add_test(NAME signer/session-lock COMMAND test-session-lock)
  set_tests_properties(signer/session-lock PROPERTIES TIMEOUT 60 LABELS "signer;security;unit"
    ENVIRONMENT "GSETTINGS_BACKEND=memory;GSETTINGS_SCHEMA_DIR=${CMAKE_BINARY_DIR}/apps/grotto")
endif()

foreach(resource_test test-approval-integration test-desktop-activation)
  if(TARGET ${resource_test})
    add_dependencies(${resource_test} grotto_resources)
  endif()
endforeach()

# Only the real GTK GUI workers encounter these source-proven upstream leaks.
# Controller/nip55l fixture ownership is checked without any LSan suppression;
# the controller's separate GTK presentation child uses the GUI-only rules.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND (GNOSTR_ENABLE_ASAN OR GO_ENABLE_ASAN))
  if(TARGET test-approval-controller)
    target_compile_definitions(test-approval-controller PRIVATE
      GROTTO_GUI_LSAN_OPTIONS="suppressions=${CMAKE_CURRENT_SOURCE_DIR}/lsan.supp:print_suppressions=1")
  endif()
  # Every suite that renders real GTK widgets reaches the same Pango,
  # fontconfig and libadwaita owners (nostrc-0cfsg.36.24); their recursive
  # stacks pass ASan's default 30 frames before the named owner.
  foreach(gui_suite signer/approval-integration signer/onboarding signer/ui-layout signer/ui-accessibility
      signer/ui signer/approval-dialog signer/qr-scanner signer/desktop-contract
      signer/remote-signing signer/profile-integration signer/dialog-sizing)
    if(TEST ${gui_suite})
      set_property(TEST ${gui_suite} APPEND PROPERTY ENVIRONMENT
        "LSAN_OPTIONS=suppressions=${CMAKE_CURRENT_SOURCE_DIR}/lsan.supp:print_suppressions=1")
      set_property(TEST ${gui_suite} APPEND PROPERTY ENVIRONMENT_MODIFICATION
        "ASAN_OPTIONS=string_append::malloc_context_size=100")
    endif()
  endforeach()
  foreach(gui_suite signer/ui-layout signer/ui-accessibility signer/dialog-sizing)
    # CI's Xvfb has no hardware GL. Render the same GTK scene directly in
    # software rather than spending sanitizer time in Mesa's software GL path.
    set_property(TEST ${gui_suite} APPEND PROPERTY ENVIRONMENT
      "GSK_RENDERER=cairo" "GDK_DISABLE=gl")
    # Already RUN_SERIAL; hosted ASan wall time sits at 102-120 s of the native
    # 120 s budget (PR #58 117 s, PR #61 118 s and one timeout), so under ASan
    # only the limit scales for sanitizer overhead (nostrc-0cfsg.36.24).
    set_tests_properties(${gui_suite} PROPERTIES TIMEOUT 240)
  endforeach()
endif()

# Private HOME/XDG_* and NOSTRC_TEST_ISOLATION for every test above
# (nostrc-wqn0u). Must stay last, after every add_test() in this directory.
if (BUILD_TESTING)
  include(${CMAKE_SOURCE_DIR}/cmake/NostrcTestIsolation.cmake)
  nostrc_isolate_tests(grotto-tests-test-homes)
endif()
