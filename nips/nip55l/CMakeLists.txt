include("${CMAKE_CURRENT_LIST_DIR}/../../cmake/NostrcVisibility.cmake")

cmake_minimum_required(VERSION 3.22)

set(NIP55L_INC ${CMAKE_CURRENT_SOURCE_DIR}/include)

# Consent policy must be owner-approved before it can enter a shipped build.
file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/src/glib/signer_permission_policy.h"
  _nip55l_proposed_policy REGEX "[Pp][Rr][Oo][Pp][Oo][Ss][Ee][Dd]")
if(_nip55l_proposed_policy)
  message(FATAL_ERROR "nip55l: proposed consent policy cannot be shipped")
endif()

set(NIP55L_CORE_SRC
  ${CMAKE_CURRENT_SOURCE_DIR}/src/core/signer_ops.c
)

add_library(nostr_nip55l_core ${NIP55L_CORE_SRC})
nostrc_library_visibility(nostr_nip55l_core NOSTR_NIP55L_API
  nostr/nip55l/export.h "${CMAKE_INSTALL_INCLUDEDIR}/nostr/nip55l")

# nostrc-o8mx: real SONAMEs for the shared build (libnostr_nip55l_core.so.0
# -> .so.0.4.0, same for _glib), like libnip19/libnip34 (nostrc-4c0o). The
# version comes from NOSTR_NIP55L_VERSION_* in signer_ops.h, the component's
# single source of truth. Pre-1.0: SOVERSION changes on any ABI break.
file(STRINGS ${NIP55L_INC}/nostr/nip55l/signer_ops.h _nip55l_ver
     REGEX "^#define NOSTR_NIP55L_VERSION_(MAJOR|MINOR|PATCH) [0-9]+")
foreach(_part MAJOR MINOR PATCH)
  string(REGEX REPLACE ".*NOSTR_NIP55L_VERSION_${_part} ([0-9]+).*" "\\1"
         NIP55L_VERSION_${_part} "${_nip55l_ver}")
endforeach()
set(NIP55L_VERSION "${NIP55L_VERSION_MAJOR}.${NIP55L_VERSION_MINOR}.${NIP55L_VERSION_PATCH}")
if (NOT NIP55L_VERSION MATCHES "^[0-9]+\\.[0-9]+\\.[0-9]+$")
  message(FATAL_ERROR "nip55l: cannot parse NOSTR_NIP55L_VERSION_* from signer_ops.h")
endif()
set(NIP55L_SOVERSION 0)
set_target_properties(nostr_nip55l_core PROPERTIES
  VERSION ${NIP55L_VERSION} SOVERSION ${NIP55L_SOVERSION})
target_include_directories(nostr_nip55l_core PUBLIC
  ${NIP55L_INC}
  ${CMAKE_SOURCE_DIR}/libnostr/include
  ${CMAKE_BINARY_DIR}/libnostr/generated
  ${CMAKE_SOURCE_DIR}/nips/nip04/include
  ${CMAKE_SOURCE_DIR}/nips/nip44/include
  ${CMAKE_SOURCE_DIR}/nips/nip19/include
)
find_package(OpenSSL REQUIRED)
find_package(Threads REQUIRED)
find_library(SECP256K1_LIB NAMES secp256k1 REQUIRED)
target_link_libraries(nostr_nip55l_core PUBLIC nostr nip04 nip06 nip19 nostr_nip44_core OpenSSL::Crypto ${SECP256K1_LIB})
target_link_libraries(nostr_nip55l_core PRIVATE Threads::Threads)
# Custody-owned NIP-49 management export (G04), with the adapter's once-only
# Unicode NFKC normalization. Core-only builds still support explicit raw nsec.
if (TARGET nostr_nip49_glib)
  target_link_libraries(nostr_nip55l_core PRIVATE nostr_nip49_glib)
  target_compile_definitions(nostr_nip55l_core PRIVATE NIP55L_HAVE_NIP49_EXPORT=1)
endif()

# Key storage backend. auto: the Keychain on macOS, libsecret elsewhere.
# "libsecret" on macOS is for smoke and test builds, which must never write
# to the developer's login Keychain (nostrc-2hmd): keys then go to whatever
# org.freedesktop.secrets the session bus provides (a throwaway one).
set(NIP55L_SECRET_BACKEND "auto" CACHE STRING
    "nip55l key storage backend: auto, libsecret or keychain")
set_property(CACHE NIP55L_SECRET_BACKEND PROPERTY STRINGS auto libsecret keychain)
if (NOT NIP55L_SECRET_BACKEND MATCHES "^(auto|libsecret|keychain)$")
  message(FATAL_ERROR "NIP55L_SECRET_BACKEND must be auto, libsecret or keychain "
                      "(got '${NIP55L_SECRET_BACKEND}')")
endif()
if (NIP55L_SECRET_BACKEND STREQUAL "keychain" AND NOT APPLE)
  message(FATAL_ERROR "NIP55L_SECRET_BACKEND=keychain needs macOS")
endif()
set(NIP55L_USE_LIBSECRET OFF)
set(NIP55L_USE_KEYCHAIN OFF)
if (NIP55L_SECRET_BACKEND STREQUAL "libsecret" OR
    (NIP55L_SECRET_BACKEND STREQUAL "auto" AND NOT APPLE))
  set(NIP55L_USE_LIBSECRET ON)
elseif (APPLE)
  set(NIP55L_USE_KEYCHAIN ON)
endif()

# Optional libsecret for key storage
if (PkgConfig_FOUND)
  if (NIP55L_USE_LIBSECRET)
    pkg_check_modules(LIBSECRET QUIET IMPORTED_TARGET libsecret-1)
    if (NIP55L_SECRET_BACKEND STREQUAL "libsecret" AND NOT LIBSECRET_FOUND)
      message(FATAL_ERROR "NIP55L_SECRET_BACKEND=libsecret, but libsecret-1 was not found")
    endif()
    if (LIBSECRET_FOUND)
      target_link_libraries(nostr_nip55l_core PUBLIC PkgConfig::LIBSECRET)
      target_compile_definitions(nostr_nip55l_core PRIVATE -DNIP55L_HAVE_LIBSECRET)
      # nostrc-bml6: the key schema is owned by gnome/seahorse (gnostr-secret).
      # PRIVATE so its usage requirements do not leak into consumers.
      if (NOT TARGET gnostr-secret)
        add_subdirectory(${CMAKE_SOURCE_DIR}/gnome/seahorse
                         ${CMAKE_BINARY_DIR}/gnome/seahorse)
      endif()
      target_link_libraries(nostr_nip55l_core PRIVATE gnostr-secret)
    endif()
  endif()
endif()

# macOS Keychain (the default backend there). The frameworks are located on
# every macOS build: the Keychain migration test compiles its own copy of
# signer_ops.c against a throwaway keychain whatever the daemon's backend.
if (APPLE)
  find_library(SECURITY_FRAMEWORK Security)
  find_library(COREFOUNDATION_FRAMEWORK CoreFoundation)
endif()
if (NIP55L_USE_KEYCHAIN)
  if (SECURITY_FRAMEWORK AND COREFOUNDATION_FRAMEWORK)
    target_link_libraries(nostr_nip55l_core PUBLIC ${SECURITY_FRAMEWORK} ${COREFOUNDATION_FRAMEWORK})
    target_compile_definitions(nostr_nip55l_core PRIVATE -DNIP55L_HAVE_KEYCHAIN)
    message(STATUS "NIP-55L: Using macOS Keychain for secure storage")
  endif()
endif()

# Optionally build GLib DBus service if GIO is available and NIP55L is enabled
# (the GLib/DBus layer requires Unix D-Bus which isn't available on Windows)
include(CheckIncludeFile)
find_package(PkgConfig QUIET)
if (PkgConfig_FOUND AND ENABLE_NIP55L)
  pkg_check_modules(GIO QUIET IMPORTED_TARGET gio-2.0>=2.50 gobject-2.0>=2.50)
endif()

if (GIO_FOUND AND ENABLE_NIP55L)
  # The explicit legacy default is a daemon GSettings contract on every backend.
  target_link_libraries(nostr_nip55l_core PRIVATE PkgConfig::GIO)
  target_compile_definitions(nostr_nip55l_core PRIVATE NIP55L_HAVE_GSETTINGS=1)
  # Generate DBus glue from XML using gdbus-codegen
  find_program(GDBUS_CODEGEN gdbus-codegen)
  if (NOT GDBUS_CODEGEN)
    message(FATAL_ERROR "gdbus-codegen not found; required to build NIP-55L GLib service/client")
  endif()

  set(DBUS_XML ${CMAKE_CURRENT_SOURCE_DIR}/dbus/org.nostr.Signer.xml)
  set(GENERATED_DIR ${CMAKE_CURRENT_BINARY_DIR}/generated)
  file(MAKE_DIRECTORY ${GENERATED_DIR})

  set(GENERATED_DBUS_C ${GENERATED_DIR}/signer_dbus.c)
  set(GENERATED_DBUS_H ${GENERATED_DIR}/signer_dbus.h)

  add_custom_command(
    OUTPUT ${GENERATED_DBUS_C} ${GENERATED_DBUS_H}
    COMMAND ${GDBUS_CODEGEN}
            --interface-prefix org.nostr.
            --c-namespace Nostr
            --symbol-decorator NOSTR_NIP55L_GLIB_API
            --symbol-decorator-header nostr/nip55l/glib-export.h
            --generate-c-code ${GENERATED_DIR}/signer_dbus
            ${DBUS_XML}
    DEPENDS ${DBUS_XML}
    VERBATIM)

  # D-Bus bindings are the GLib library's public surface. The approval gate,
  # caller resolver and permission evaluator stay private to daemon consumers.
  add_library(nostr_nip55l_glib ${GENERATED_DBUS_C})
  nostrc_library_visibility(nostr_nip55l_glib NOSTR_NIP55L_GLIB_API
    nostr/nip55l/glib-export.h "${CMAKE_INSTALL_INCLUDEDIR}/nostr/nip55l")
  target_link_libraries(nostr_nip55l_glib PUBLIC nostr_nip55l_core PkgConfig::GIO)
  target_compile_options(nostr_nip55l_glib PRIVATE -Wall -Wextra -Wpedantic -Werror)
  # GCC diagnoses the callback casts emitted by gdbus-codegen. Keep -Werror
  # and all other diagnostics on the generated file and leave the service's
  # handwritten sources under -Wpedantic.
  if (CMAKE_C_COMPILER_ID STREQUAL "GNU")
    set_source_files_properties(${GENERATED_DBUS_C} PROPERTIES COMPILE_OPTIONS "-Wno-pedantic")
  elseif (CMAKE_C_COMPILER_ID MATCHES "Clang")
    set_source_files_properties(${GENERATED_DBUS_C} PROPERTIES COMPILE_OPTIONS "-Wno-error=pedantic")
  endif()
  target_include_directories(nostr_nip55l_glib PUBLIC
    $<BUILD_INTERFACE:${GENERATED_DIR}>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}/nostr/nip55l>)
  set_target_properties(nostr_nip55l_glib PROPERTIES
    VERSION ${NIP55L_VERSION} SOVERSION ${NIP55L_SOVERSION})
  install(FILES ${GENERATED_DBUS_H} DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/nostr/nip55l)

  add_library(nostr_nip55l_service STATIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src/glib/signer_service_g.c
    ${CMAKE_CURRENT_SOURCE_DIR}/src/glib/signer_approval_service.c
    ${CMAKE_CURRENT_SOURCE_DIR}/src/glib/signer_permissions.c
    ${CMAKE_CURRENT_SOURCE_DIR}/src/glib/signer_caller.c
    ${CMAKE_CURRENT_SOURCE_DIR}/src/glib/signer_nip5f.c
  )
  nostrc_library_visibility(nostr_nip55l_service NOSTR_NIP55L_SERVICE_API
    nostr/nip55l/service-export.h "${CMAKE_INSTALL_INCLUDEDIR}/nostr/nip55l")
  target_link_libraries(nostr_nip55l_service PUBLIC nostr_nip55l_glib)
  # The NIP-5F socket, gated like the D-Bus methods (nostrc-q23h).
  if (TARGET nostr_nip5f_core)
    target_link_libraries(nostr_nip55l_service PRIVATE nostr_nip5f_core)
    target_compile_definitions(nostr_nip55l_service PRIVATE NIP55L_HAVE_NIP5F)
  endif()
  target_include_directories(nostr_nip55l_service
    PUBLIC
      ${NIP55L_INC}
      ${CMAKE_CURRENT_SOURCE_DIR}/include
    PRIVATE
      ${GENERATED_DIR}
  )
  set_target_properties(nostr_nip55l_service PROPERTIES
    VERSION ${NIP55L_VERSION} SOVERSION ${NIP55L_SOVERSION})
  # Fail-fast hygiene for GLib signer target
  target_compile_options(nostr_nip55l_service PRIVATE -Wall -Wextra -Wpedantic -Werror)
  target_include_directories(nostr_nip55l_service PUBLIC ${NIP55L_INC})
  target_compile_definitions(nostr_nip55l_service PRIVATE -DNIP55L_HAVE_GIO)
  target_link_libraries(nostr_nip55l_service PUBLIC nostr_nip55l_core PkgConfig::GIO)

  # --- Caller identity and trust (nip55l 0.4.0: nostrc-phk4, nostrc-1e31) ---
  # ProcessFD from GetConnectionCredentials (pidfd) needs GUnixFDList.
  pkg_check_modules(NIP55L_GIOUNIX QUIET IMPORTED_TARGET gio-unix-2.0)
  if (NIP55L_GIOUNIX_FOUND)
    target_link_libraries(nostr_nip55l_service PRIVATE PkgConfig::NIP55L_GIOUNIX)
    target_compile_definitions(nostr_nip55l_service PRIVATE NIP55L_HAVE_GIO_UNIX)
  endif()
  include(GNUInstallDirs)
  # Executables that may name the web origin they act for (the browser
  # bridge) and executables that may answer ApproveRequest (the approval UI).
  # Colon-separated absolute paths; matched by path AND device/inode.
  set(NIP55L_ORIGIN_BRIDGE_PATHS "${CMAKE_INSTALL_FULL_LIBEXECDIR}/nostr-signer-webext-host"
      CACHE STRING "Executables allowed to assert a web origin as app_id (colon-separated)")
  # Named NIP55L_APPROVAL_UI_* since W31: the old NIP55L_APPROVER_* cache
  # entries of an existing build tree still hold the pre-rename signer names
  # and must not be picked up.
  set(NIP55L_APPROVAL_UI_PATHS "${CMAKE_INSTALL_FULL_BINDIR}/grotto"
      CACHE STRING "Executables allowed to call ApproveRequest (colon-separated)")
  # Relocatable bundles (AppImage, nostrc-mevv): also trust the approval UI
  # by this file name in the directory of the daemon's own executable, pinned
  # by path and device/inode at daemon start. In addition to the paths above.
  set(NIP55L_APPROVAL_UI_SIBLING "grotto"
      CACHE STRING "Approval UI file name trusted next to the daemon executable (empty = off)")
  set(NIP55L_APPROVAL_UI_FLATPAK_ID "org.nostr.Grotto"
      CACHE STRING "Flatpak app id allowed to call ApproveRequest (empty = none)")
  # Bus name the approval UI owns; without an owner, calls that need a prompt
  # fail at once instead of waiting for an answer that cannot come.
  set(NIP55L_APPROVAL_UI_BUS_NAME "org.nostr.Grotto"
      CACHE STRING "Well-known name of the approval UI (empty = do not check)")
  # First-party services that run without a UI and read the npub / relays
  # (nostr-homed session helpers) or open the secrets envelope at login
  # (nostr-homectl). "<kind>[,<kind>]@<exe>[:<exe>]" groups, "+"-separated.
  set(_nip55l_bin "${CMAKE_INSTALL_FULL_BINDIR}")
  set(_nip55l_readers "${_nip55l_bin}/nostr-homectl:${_nip55l_bin}/nostrfs:${_nip55l_bin}/nostr-home-fuse:${_nip55l_bin}/nostr-home-syncd:${_nip55l_bin}/nostr-home-fetch:${_nip55l_bin}/nostr-homed-provision:${_nip55l_bin}/nostr-home-status:${CMAKE_INSTALL_FULL_LIBEXECDIR}/nostr-notify-daemon")
  set(NIP55L_DEFAULT_GRANTS
      "get_public_key,get_relays@${_nip55l_readers}+nip44_decrypt@${_nip55l_bin}/nostr-homectl"
      CACHE STRING "Built-in grants for first-party headless services")
  target_compile_definitions(nostr_nip55l_service PRIVATE
    "NIP55L_ORIGIN_BRIDGE_PATHS=\"${NIP55L_ORIGIN_BRIDGE_PATHS}\""
    "NIP55L_APPROVER_PATHS=\"${NIP55L_APPROVAL_UI_PATHS}\""
    "NIP55L_MANAGER_PATHS=\"${CMAKE_INSTALL_FULL_BINDIR}/nostr-settings\""
    "NIP55L_APPROVER_SIBLING=\"${NIP55L_APPROVAL_UI_SIBLING}\""
    "NIP55L_APPROVER_FLATPAK_ID=\"${NIP55L_APPROVAL_UI_FLATPAK_ID}\""
    "NIP55L_APPROVER_BUS_NAME=\"${NIP55L_APPROVAL_UI_BUS_NAME}\""
    "NIP55L_DEFAULT_GRANTS=\"${NIP55L_DEFAULT_GRANTS}\"")
  # Test builds only: NOSTR_SIGNER_TEST_ORIGIN_BRIDGES / NOSTR_SIGNER_TEST_APPROVERS
  # replace the two executable lists so CTest can drive the real daemon from
  # build-tree binaries. Distro packages configure BUILD_TESTING=OFF.
  if (NOT DEFINED NIP55L_TEST_TRUST_ENV)
    set(NIP55L_TEST_TRUST_ENV ${BUILD_TESTING})
  endif()
  option(NIP55L_TEST_TRUST_ENV "Honour NOSTR_SIGNER_TEST_* trust overrides (test builds)" ${NIP55L_TEST_TRUST_ENV})
  if (NIP55L_TEST_TRUST_ENV)
    target_compile_definitions(nostr_nip55l_service PRIVATE NIP55L_TEST_TRUST_ENV=1)
    target_compile_definitions(nostr_nip55l_core PRIVATE NIP55L_TEST_TRUST_ENV=1)
  endif()
  # Ensure NIP-04 secure functions are available to executables linking the GLib target
  target_link_libraries(nostr_nip55l_service PUBLIC nip04)

  # The interface definition, for clients' gdbus-codegen / introspection.
  # This file is the only copy in the tree (nostrc-56id).
  install(FILES ${DBUS_XML} DESTINATION ${CMAKE_INSTALL_DATADIR}/dbus-1/interfaces)
  # Grotto shares the exact caller check and gate/evaluator, not a public
  # authorization wrapper. These implementation headers have no API/ABI promise
  # and are not added to the target's PUBLIC include directories.
  install(FILES src/glib/signer_caller.h src/glib/signer_gate.h
    src/glib/signer_approval_service.h src/glib/signer_permissions.h
    DESTINATION ${CMAKE_INSTALL_LIBEXECDIR}/grotto/private/nip55l)

  add_executable(nostr-signer-daemon ${CMAKE_CURRENT_SOURCE_DIR}/src/glib/daemon_main.c)
  target_link_libraries(nostr-signer-daemon PRIVATE nostr_nip55l_service PkgConfig::GIO)

  # CLI tool
  add_executable(nostr-signer-cli ${CMAKE_CURRENT_SOURCE_DIR}/src/cli/signer_cli.c)
  target_link_libraries(nostr-signer-cli PRIVATE PkgConfig::GIO)

  install(TARGETS nostr_nip55l_glib nostr-signer-daemon nostr-signer-cli)
  install(TARGETS nostr_nip55l_service
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBEXECDIR}/grotto/private/nip55l)

  # D-Bus activation for org.nostr.Signer is owned by apps/grotto
  # (its daemon exports this same GLib service). Installing a second
  # org.nostr.Signer.service here would collide on the same path, so the
  # standalone daemon's activation file is opt-in for headless installs that
  # ship no grotto. The template is configured, never copied: an
  # installed file must carry an absolute Exec= path, not a CMake literal.
  if (ENABLE_NIP55L_STANDALONE_ACTIVATION)
    include(GNUInstallDirs)
    configure_file(${CMAKE_CURRENT_SOURCE_DIR}/dbus/org.nostr.Signer.service.in
                   ${CMAKE_CURRENT_BINARY_DIR}/org.nostr.Signer.service @ONLY)
    install(FILES ${CMAKE_CURRENT_BINARY_DIR}/org.nostr.Signer.service
            DESTINATION ${CMAKE_INSTALL_DATAROOTDIR}/dbus-1/services)
    if (BUILD_TESTING)
      add_test(NAME nip55l_dbus_service_configured
               COMMAND ${CMAKE_COMMAND}
                       -DSERVICE_FILE=${CMAKE_CURRENT_BINARY_DIR}/org.nostr.Signer.service
                       -P ${CMAKE_SOURCE_DIR}/cmake/CheckDbusServiceFile.cmake)
    endif()
  endif()
endif()

# The binary NIP-44 lane needs no D-Bus to be exercised: the service handlers
# are pass-throughs over these ops, so the ops are where the guarantee lives.
if (BUILD_TESTING)
  add_executable(test_nip55l_nip44_b64 ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_nip55l_nip44_b64.c)
  target_link_libraries(test_nip55l_nip44_b64 PRIVATE nostr_nip55l_core nostr_nip44_core nostr)
  add_test(NAME nip55l_nip44_b64 COMMAND test_nip55l_nip44_b64)
  set_tests_properties(nip55l_nip44_b64 PROPERTIES LABELS "nip55l;signer;unit;nip44-binary" TIMEOUT 60)

  # Core contract tests for the D1.a / D2 landings: SignEvent returns the
  # complete signed event JSON, GetRelays reads explicit per-user config only.
  # Most unit tests provision throwaway keys via the environment. Selector
  # safety also probes absent identities: keep its libsecret lookup off the
  # real session bus. Fuzz harnesses and the private-bus contract test follow.
  pkg_check_modules(NIP55L_TEST_GLIB REQUIRED IMPORTED_TARGET glib-2.0)
  get_filename_component(_nip55l_test_common "${CMAKE_CURRENT_SOURCE_DIR}/../../tests/common" ABSOLUTE)
  target_include_directories(test_nip55l_nip44_b64 PRIVATE "${_nip55l_test_common}")
  foreach(t sign_event_json getrelays)
    add_executable(test_nip55l_${t} ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_${t}.c)
    target_link_libraries(test_nip55l_${t} PRIVATE nostr_nip55l_core nostr_nip44_core nostr)
    target_include_directories(test_nip55l_${t} PRIVATE "${_nip55l_test_common}")
    target_compile_options(test_nip55l_${t} PRIVATE -Wall -Wextra -Werror)
    add_test(NAME nip55l_${t} COMMAND test_nip55l_${t})
    set_tests_properties(nip55l_${t} PROPERTIES LABELS "nip55l;signer;unit" TIMEOUT 60)
  endforeach()

  target_link_libraries(test_nip55l_getrelays PRIVATE PkgConfig::NIP55L_TEST_GLIB)

  add_executable(test_nip55l_selector_safety ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_selector_safety.c)
  target_link_libraries(test_nip55l_selector_safety PRIVATE nostr_nip55l_core nostr nip19)
  target_include_directories(test_nip55l_selector_safety PRIVATE "${_nip55l_test_common}")
  target_compile_options(test_nip55l_selector_safety PRIVATE -Wall -Wextra -Werror)
  add_test(NAME nip55l_selector_safety COMMAND test_nip55l_selector_safety)
  set(_nip55l_selector_home "${CMAKE_CURRENT_BINARY_DIR}/selector-safety-home")
  file(MAKE_DIRECTORY "${_nip55l_selector_home}/config" "${_nip55l_selector_home}/data"
                      "${_nip55l_selector_home}/cache")
  set_tests_properties(nip55l_selector_safety PROPERTIES
    LABELS "nip55l;signer;unit" TIMEOUT 60
    ENVIRONMENT "DBUS_SESSION_BUS_ADDRESS=unix:path=/nonexistent;HOME=${_nip55l_selector_home};XDG_CONFIG_HOME=${_nip55l_selector_home}/config;XDG_DATA_HOME=${_nip55l_selector_home}/data;XDG_CACHE_HOME=${_nip55l_selector_home}/cache")

  # Profile guard (nostrc-wqn0u): under test the key store is off limits.
  add_executable(test_nip55l_profile_guard ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_profile_guard.c)
  target_include_directories(test_nip55l_profile_guard PRIVATE "${_nip55l_test_common}")
  target_link_libraries(test_nip55l_profile_guard PRIVATE nostr_nip55l_core nostr PkgConfig::NIP55L_TEST_GLIB)
  target_compile_options(test_nip55l_profile_guard PRIVATE -Wall -Wextra -Werror)
  if ((NIP55L_USE_LIBSECRET AND LIBSECRET_FOUND) OR
      (NIP55L_USE_KEYCHAIN AND SECURITY_FRAMEWORK AND COREFOUNDATION_FRAMEWORK))
    target_compile_definitions(test_nip55l_profile_guard PRIVATE NIP55L_TEST_HAVE_STORE)
  endif()
  if (NIP55L_USE_LIBSECRET AND LIBSECRET_FOUND)
    target_compile_definitions(test_nip55l_profile_guard PRIVATE NIP55L_TEST_HAVE_LIBSECRET_STORE)
  endif()
  add_test(NAME nip55l_profile_guard COMMAND test_nip55l_profile_guard)
  set_tests_properties(nip55l_profile_guard PROPERTIES LABELS "nip55l;signer;unit" TIMEOUT 60)

  # macOS Keychain import of pre-e5nz GNostr client keys (nostrc-de9h). The
  # migration is compiled into the test with NIP55L_KEYCHAIN_TEST_HOOKS so it
  # runs against a throwaway keychain file, never the login keychain.
  if (APPLE AND SECURITY_FRAMEWORK AND COREFOUNDATION_FRAMEWORK)
    add_executable(test_nip55l_keychain_migration
      ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_keychain_migration.c
      ${CMAKE_CURRENT_SOURCE_DIR}/src/core/signer_ops.c)
    target_include_directories(test_nip55l_keychain_migration PRIVATE
      $<TARGET_PROPERTY:nostr_nip55l_core,INCLUDE_DIRECTORIES>)
    target_compile_definitions(test_nip55l_keychain_migration PRIVATE
      NOSTR_NIP55L_CORE_STATIC_DEFINE NIP55L_HAVE_KEYCHAIN NIP55L_KEYCHAIN_TEST_HOOKS)
    target_link_libraries(test_nip55l_keychain_migration PRIVATE
      nostr nip04 nip06 nip19 nostr_nip44_core OpenSSL::Crypto ${SECP256K1_LIB}
      ${SECURITY_FRAMEWORK} ${COREFOUNDATION_FRAMEWORK})
    target_compile_options(test_nip55l_keychain_migration PRIVATE -Wall -Wextra -Werror)
    add_test(NAME nip55l_keychain_migration COMMAND test_nip55l_keychain_migration)
    set_tests_properties(nip55l_keychain_migration PROPERTIES
      LABELS "nip55l;signer;unit;keyring" TIMEOUT 60)
  endif()

  # Unified libsecret key schema (nostrc-bml6): schema shape, identity and
  # legacy attribute mapping, Seahorse label. Pure functions, no keyring.
  if (TARGET gnostr-secret)
    add_executable(test_nip55l_keyring_schema
      ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_keyring_schema.c)
    target_link_libraries(test_nip55l_keyring_schema PRIVATE gnostr-secret)
    target_compile_options(test_nip55l_keyring_schema PRIVATE -Wall -Wextra -Werror)
    add_test(NAME nip55l_keyring_schema COMMAND test_nip55l_keyring_schema)
    set_tests_properties(nip55l_keyring_schema PROPERTIES
      LABELS "nip55l;signer;unit;keyring" TIMEOUT 60)
  endif()

  # --- Real-service D-Bus contract test (nostrc-tf3b) -----------------------
  # Spins up a private session bus with GTestDBus, spawns the actual
  # nostr-signer-daemon on it, and drives StoreKey / GetPublicKey / SignEvent
  # / NIP44EncryptB64 / NIP44DecryptB64 / GetRelays / ClearKey through the
  # generated gdbus glue. Requires the GLib service + the daemon binary
  # (so gated on GIO_FOUND + ENABLE_NIP55L, matching the daemon target).
  if (GIO_FOUND AND ENABLE_NIP55L)
    add_executable(test_nip55l_dbus_contract
      ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_signer_dbus_contract.c)
    include(${CMAKE_SOURCE_DIR}/cmake/NostrcTestBus.cmake)
    target_link_libraries(test_nip55l_dbus_contract PRIVATE
      nostr_nip55l_core nostr nostr_nip44_core PkgConfig::GIO nostr_nip55l_service nostrc-test-bus)
    # signer_caller.h: the test derives its own principal the daemon's way.
    target_include_directories(test_nip55l_dbus_contract PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/src/glib)
    target_compile_options(test_nip55l_dbus_contract PRIVATE
      -Wall -Wextra -Werror)
    # The test locates the daemon by absolute build path.
    target_compile_definitions(test_nip55l_dbus_contract PRIVATE
      "NIP55L_DAEMON_PATH=\"$<TARGET_FILE:nostr-signer-daemon>\"")
    add_dependencies(test_nip55l_dbus_contract nostr-signer-daemon)
    # Phase 3 (nostrc-bml6): real gnome-keyring on the private bus, when
    # the signer was built against libsecret.
    if (TARGET gnostr-secret)
      target_link_libraries(test_nip55l_dbus_contract PRIVATE gnostr-secret)
      target_compile_definitions(test_nip55l_dbus_contract PRIVATE NIP55L_TEST_HAVE_LIBSECRET)
    endif()
    # The test includes the real core with cache barriers, but no custody
    # backend. It exercises publication/clear versus resolve/sign without
    # ever reaching the developer's key store.
    add_executable(test_nip55l_cache_concurrency
      ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_signer_cache_concurrency.c)
    target_include_directories(test_nip55l_cache_concurrency PRIVATE
      $<TARGET_PROPERTY:nostr_nip55l_core,INCLUDE_DIRECTORIES>)
    target_link_libraries(test_nip55l_cache_concurrency PRIVATE
      nostr nip04 nip06 nip19 nostr_nip44_core OpenSSL::Crypto ${SECP256K1_LIB}
      PkgConfig::GIO Threads::Threads)
    target_compile_definitions(test_nip55l_cache_concurrency PRIVATE NOSTR_NIP55L_CORE_STATIC_DEFINE)
    target_compile_options(test_nip55l_cache_concurrency PRIVATE -Wall -Wextra -Werror)
    add_test(NAME nip55l_cache_concurrency COMMAND test_nip55l_cache_concurrency)
    set_tests_properties(nip55l_cache_concurrency PROPERTIES
      LABELS "nip55l;signer;unit;concurrency" TIMEOUT 60)

    add_executable(test_nip55l_approval_service
      ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_signer_approval_service.c)
    target_link_libraries(test_nip55l_approval_service PRIVATE nostr_nip55l_service)
    target_include_directories(test_nip55l_approval_service PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/glib)
    target_compile_options(test_nip55l_approval_service PRIVATE -Wall -Wextra -Werror)
    if (NIP55L_TEST_TRUST_ENV)
      target_compile_definitions(test_nip55l_approval_service PRIVATE NIP55L_TEST_TRUST_ENV)
    endif()
    add_executable(test_signer_permissions ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_signer_permissions.c)
    target_link_libraries(test_signer_permissions PRIVATE nostr_nip55l_service)
    target_include_directories(test_signer_permissions PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/glib)
    target_compile_options(test_signer_permissions PRIVATE -Wall -Wextra -Werror)
    if (NIP55L_TEST_TRUST_ENV)
      target_compile_definitions(test_signer_permissions PRIVATE NIP55L_TEST_TRUST_ENV)
    endif()
    add_test(NAME signer/permissions COMMAND test_signer_permissions -p /permissions)
    add_test(NAME signer/trust-tiers COMMAND test_signer_permissions -p /trust-tiers)
    set_tests_properties(signer/permissions signer/trust-tiers PROPERTIES LABELS "nip55l;signer;unit" TIMEOUT 60)
    add_test(NAME nip55l_approval_service COMMAND test_nip55l_approval_service)
    set_tests_properties(nip55l_approval_service PROPERTIES LABELS "nip55l;signer;unit" TIMEOUT 60)
    add_test(NAME nip55l_dbus_contract COMMAND test_nip55l_dbus_contract)
    set_tests_properties(nip55l_dbus_contract PROPERTIES
      LABELS "nip55l;signer;integration;dbus"
      TIMEOUT 120)
    if (TARGET gnostr-secret)
      add_test(NAME nip55l_fake_secret_service_contract
        COMMAND test_nip55l_dbus_contract --fake-secret-service-contract)
      set_tests_properties(nip55l_fake_secret_service_contract PROPERTIES
        LABELS "nip55l;signer;integration;dbus;libsecret"
        TIMEOUT 120)
    endif()
    # nostrc-oauv: a check that fails with the daemon and private bus up ends
    # the test at once. Without the test's exit teardown the orphaned
    # dbus-daemon kept ctest's output open until the timeout, and on macOS
    # GTestDBus's watcher crashed in strlen(NULL) instead of killing it (on
    # Linux the watcher kills it and says "cleaning up pid").
    add_test(NAME nip55l_dbus_contract_fail_teardown COMMAND test_nip55l_dbus_contract)
    set_tests_properties(nip55l_dbus_contract_fail_teardown PROPERTIES
      ENVIRONMENT "NIP55L_TEST_FAIL_WITH_FIXTURE_UP=1"
      PASS_REGULAR_EXPRESSION "injected failure with the fixture up"
      FAIL_REGULAR_EXPRESSION "AddressSanitizer|cleaning up pid"
      LABELS "nip55l;signer;integration;dbus"
      TIMEOUT 30)
  endif()

  # --- libFuzzer harnesses + corpus replay (nostrc-tf3b) --------------------
  # Shape matches tests/CMakeLists.txt: with ENABLE_FUZZING_RUNTIME=ON the
  # target is a libFuzzer binary (Clang only); otherwise it is a deterministic
  # corpus-replay binary that links tests/fuzz_driver_main.c and can run
  # under ctest with either GCC or Clang.
  if (ENABLE_FUZZING)
    set(NIP55L_FUZZ_TARGETS
      relays             fuzz_relays.c              relays
      sign_event_json    fuzz_sign_event_json.c     sign_event
      nip44_b64          fuzz_nip44_b64.c           nip44_b64
      decrypt_zap_event  fuzz_decrypt_zap_event.c   zap_event
    )
    list(LENGTH NIP55L_FUZZ_TARGETS _nip55l_fuzz_len)
    math(EXPR _nip55l_fuzz_last "${_nip55l_fuzz_len} - 1")
    foreach(_i RANGE 0 ${_nip55l_fuzz_last} 3)
      list(GET NIP55L_FUZZ_TARGETS ${_i} _name)
      math(EXPR _j "${_i} + 1")
      math(EXPR _k "${_i} + 2")
      list(GET NIP55L_FUZZ_TARGETS ${_j} _src)
      list(GET NIP55L_FUZZ_TARGETS ${_k} _corpus)
      set(_tgt fuzz_nip55l_${_name})
      set(_src_path ${CMAKE_CURRENT_SOURCE_DIR}/tests/fuzz/${_src})
      set(_corpus_path ${CMAKE_CURRENT_SOURCE_DIR}/tests/fuzz/corpus/${_corpus})
      if (ENABLE_FUZZING_RUNTIME)
        # Live libFuzzer binary: Clang + libclang_rt.fuzzer required.
        if (NOT CMAKE_C_COMPILER_ID MATCHES "Clang")
          message(FATAL_ERROR "ENABLE_FUZZING_RUNTIME requires Clang for nip55l fuzz targets")
        endif()
        add_executable(${_tgt} ${_src_path})
        target_link_libraries(${_tgt} PRIVATE nostr_nip55l_core nostr_nip44_core nostr)
        target_compile_options(${_tgt} PRIVATE
          -fsanitize=fuzzer,address,undefined -fno-omit-frame-pointer -g)
        target_link_options(${_tgt} PRIVATE
          -fsanitize=fuzzer,address,undefined)
      else()
        # Corpus-replay binary: same fuzz object linked with the shared
        # deterministic driver from tests/fuzz_driver_main.c. Runs under
        # ctest and stays compatible with GCC.
        add_executable(${_tgt}_replay ${_src_path}
                       ${CMAKE_SOURCE_DIR}/tests/fuzz_driver_main.c)
        target_link_libraries(${_tgt}_replay PRIVATE
          nostr_nip55l_core nostr_nip44_core nostr)
        if (CMAKE_C_COMPILER_ID MATCHES "Clang|GNU")
          target_compile_options(${_tgt}_replay PRIVATE
            -fsanitize=address,undefined -fno-omit-frame-pointer -g)
          target_link_options(${_tgt}_replay PRIVATE
            -fsanitize=address,undefined)
        endif()
        add_test(NAME nip55l_fuzz_${_name}_replay
                 COMMAND ${_tgt}_replay ${_corpus_path})
        set_tests_properties(nip55l_fuzz_${_name}_replay PROPERTIES
          LABELS "nip55l;signer;fuzz;replay"
          TIMEOUT 120)
      endif()
    endforeach()
  endif()
endif()

install(TARGETS nostr_nip55l_core)
install(DIRECTORY ${NIP55L_INC}/ DESTINATION include/nostr/nip55l)

# Private HOME/XDG_* and NOSTRC_TEST_ISOLATION for every test above
# (nostrc-wqn0u). Must stay last, after every add_test() in this directory.
if (BUILD_TESTING)
  include(${CMAKE_SOURCE_DIR}/cmake/NostrcTestIsolation.cmake)
  nostrc_isolate_tests(nip55l-test-homes)
endif()
