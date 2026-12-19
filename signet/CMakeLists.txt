# SPDX-License-Identifier: MIT
#
# Signet - CMake shim for monorepo builds
#
# This is intentionally minimal and follows existing apps/* patterns.
# The primary build system for signet/ is Meson, but monorepo builds use CMake.

cmake_minimum_required(VERSION 3.22)

project(signet VERSION 0.11.0 LANGUAGES C)

if (NOT DEFINED SIGNET_ENABLE)
  option(SIGNET_ENABLE "Build Signet NIP-46 bunker service (signetd + signetctl)" ON)
endif()
if (NOT DEFINED SIGNET_ENABLE_TEST_HOOKS)
  option(SIGNET_ENABLE_TEST_HOOKS "Build test-only daemon hooks for integration harnesses (never enable for production)" OFF)
endif()

if (NOT SIGNET_ENABLE)
  message(STATUS "Signet disabled (SIGNET_ENABLE=OFF)")
endif()

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

if (SIGNET_ENABLE)

# Optional pkg-config deps (GLib/JSON-GLib) to match monorepo patterns
find_package(PkgConfig QUIET)
if (PKG_CONFIG_FOUND)
  pkg_check_modules(GLIB QUIET IMPORTED_TARGET glib-2.0)
  pkg_check_modules(JSON_GLIB QUIET IMPORTED_TARGET json-glib-1.0)
endif()

if (NOT TARGET OpenSSL::SSL OR NOT TARGET OpenSSL::Crypto)
  find_package(OpenSSL REQUIRED)
endif()

if (NOT DEFINED SIGNET_USE_SQLCIPHER)
  option(SIGNET_USE_SQLCIPHER "Link SQLCipher instead of plain SQLite for AES-256 at-rest DB encryption" OFF)
endif()

option(SIGNET_ENABLE_SESSION_EXCHANGE "Enable libcurl-backed Signet session exchange when available" ON)

if (PKG_CONFIG_FOUND)
  if (SIGNET_USE_SQLCIPHER)
    # SQLCipher exposes the same sqlite3 C API but encrypts the database at rest.
    # Reuse the SQLITE3 imported-target name so downstream linkage is unchanged.
    pkg_check_modules(SQLITE3 REQUIRED IMPORTED_TARGET sqlcipher)
  else()
    pkg_check_modules(SQLITE3 QUIET IMPORTED_TARGET sqlite3)
  endif()
  pkg_check_modules(SODIUM QUIET IMPORTED_TARGET libsodium)
  pkg_check_modules(MHD QUIET IMPORTED_TARGET libmicrohttpd)
  if (SIGNET_ENABLE_SESSION_EXCHANGE)
    pkg_check_modules(CURL QUIET IMPORTED_TARGET libcurl)
  endif()
endif()

set(SIGNET_CORE_SOURCES
  ${CMAKE_CURRENT_SOURCE_DIR}/src/signet_config.c
  ${CMAKE_CURRENT_SOURCE_DIR}/src/memory_hardening.c
  ${CMAKE_CURRENT_SOURCE_DIR}/src/secret_input.c
  ${CMAKE_CURRENT_SOURCE_DIR}/src/http_listen.c
  ${CMAKE_CURRENT_SOURCE_DIR}/src/config_reload.c
  ${CMAKE_CURRENT_SOURCE_DIR}/src/store.c
  ${CMAKE_CURRENT_SOURCE_DIR}/src/backend_admission.c
  ${CMAKE_CURRENT_SOURCE_DIR}/src/audit_logger.c
  ${CMAKE_CURRENT_SOURCE_DIR}/src/replay_cache.c
  ${CMAKE_CURRENT_SOURCE_DIR}/src/key_store.c
  ${CMAKE_CURRENT_SOURCE_DIR}/src/policy_store.c
  ${CMAKE_CURRENT_SOURCE_DIR}/src/policy_engine.c
  ${CMAKE_CURRENT_SOURCE_DIR}/src/relay_pool.c
  ${CMAKE_CURRENT_SOURCE_DIR}/src/nip46_server.c
  ${CMAKE_CURRENT_SOURCE_DIR}/src/mgmt_protocol.c
  ${CMAKE_CURRENT_SOURCE_DIR}/src/secret_json.c
  ${CMAKE_CURRENT_SOURCE_DIR}/src/store_tokens.c
  ${CMAKE_CURRENT_SOURCE_DIR}/src/store_secrets.c
  ${CMAKE_CURRENT_SOURCE_DIR}/src/store_leases.c
  ${CMAKE_CURRENT_SOURCE_DIR}/src/store_audit.c
  ${CMAKE_CURRENT_SOURCE_DIR}/src/nostr_auth.c
  ${CMAKE_CURRENT_SOURCE_DIR}/src/capability.c
  ${CMAKE_CURRENT_SOURCE_DIR}/src/bootstrap_server.c
  ${CMAKE_CURRENT_SOURCE_DIR}/src/revocation.c
  ${CMAKE_CURRENT_SOURCE_DIR}/src/dbus_common.c
  ${CMAKE_CURRENT_SOURCE_DIR}/src/dbus_unix.c
  ${CMAKE_CURRENT_SOURCE_DIR}/src/bootstrap_delivery.c
  ${CMAKE_CURRENT_SOURCE_DIR}/src/dbus_tcp.c
  ${CMAKE_CURRENT_SOURCE_DIR}/src/nip5l_transport.c
  ${CMAKE_CURRENT_SOURCE_DIR}/src/session_broker.c
  ${CMAKE_CURRENT_SOURCE_DIR}/src/credential_access.c
  ${CMAKE_CURRENT_SOURCE_DIR}/src/cli_secret_output.c
  ${CMAKE_CURRENT_SOURCE_DIR}/src/git_credential.c
  ${CMAKE_CURRENT_SOURCE_DIR}/src/ssh_agent.c
)

# Experimental FIDO2/passkeys modules.
# See docs/plans/signet-passkeys-fido-2026-07-02.md. Off by default; requires
# OpenSSL plus libcbor for CTAP2/WebAuthn CBOR/COSE handling.
if (NOT DEFINED SIGNET_ENABLE_PASSKEYS)
  option(SIGNET_ENABLE_PASSKEYS "Build experimental FIDO2/passkeys (WebAuthn authenticator) modules" OFF)
endif()
if (SIGNET_ENABLE_PASSKEYS)
  if (NOT PKG_CONFIG_FOUND)
    message(FATAL_ERROR "SIGNET_ENABLE_PASSKEYS requires pkg-config to find libcbor")
  endif()
  pkg_check_modules(LIBCBOR REQUIRED IMPORTED_TARGET libcbor)
  list(APPEND SIGNET_CORE_SOURCES
    ${CMAKE_CURRENT_SOURCE_DIR}/src/fido_crypto_openssl.c
    ${CMAKE_CURRENT_SOURCE_DIR}/src/fido_cbor.c
    ${CMAKE_CURRENT_SOURCE_DIR}/src/store_passkeys.c
    ${CMAKE_CURRENT_SOURCE_DIR}/src/fido.c
    ${CMAKE_CURRENT_SOURCE_DIR}/src/fido_ctaphid.c
  )
endif()

add_library(signet_core STATIC ${SIGNET_CORE_SOURCES})
target_include_directories(signet_core
  PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_SOURCE_DIR}/nips/nip46/include
  PRIVATE
    ${CMAKE_SOURCE_DIR}/libnostr/include
    ${CMAKE_SOURCE_DIR}/nips/nip01/include
    ${CMAKE_SOURCE_DIR}/nips/nip04/include
    ${CMAKE_SOURCE_DIR}/nips/nip17/include
    ${CMAKE_SOURCE_DIR}/nips/nip19/include
    ${CMAKE_SOURCE_DIR}/nips/nip44/include
    ${CMAKE_SOURCE_DIR}/nips/nip46/include
    ${CMAKE_SOURCE_DIR}/nips/nip11/include
)

# Link in-tree targets. NIP targets are added later in the root CMake via
# NipOptions.cmake, so use generator expressions to resolve at generate time.
target_link_libraries(signet_core PUBLIC
  nostr
  nostr_json
  $<$<TARGET_EXISTS:nip19>:nip19>
  $<$<TARGET_EXISTS:nip04>:nip04>
  $<$<TARGET_EXISTS:nostr_nip17_core>:nostr_nip17_core>
  $<$<TARGET_EXISTS:nip44>:nip44>
  $<$<TARGET_EXISTS:nostr_nip46_core>:nostr_nip46_core>
  $<$<TARGET_EXISTS:nip11>:nip11>
)

# External deps
target_link_libraries(signet_core PRIVATE OpenSSL::SSL OpenSSL::Crypto)

if (SIGNET_ENABLE_PASSKEYS)
  target_compile_definitions(signet_core PUBLIC SIGNET_ENABLE_PASSKEYS=1)
  target_link_libraries(signet_core PRIVATE PkgConfig::LIBCBOR)
endif()

if (TARGET PkgConfig::SQLITE3)
  target_link_libraries(signet_core PRIVATE PkgConfig::SQLITE3)
endif()

if (TARGET PkgConfig::SODIUM)
  target_link_libraries(signet_core PRIVATE PkgConfig::SODIUM)
endif()

# Health server: /health, /ready and /metrics endpoints via libmicrohttpd.
# libmicrohttpd is optional; when absent the daemon compiles a stub that
# reports the endpoint as disabled instead of leaving MHD_* symbols unresolved
# at link time (bead nostrc-y4u4). Compile AND link must stay in lock-step:
# selecting the real source alone without linking libmicrohttpd caused undefined
# MHD_* references when libmicrohttpd-dev headers were present but no explicit
# link edge existed.
if (TARGET PkgConfig::MHD)
  target_sources(signet_core PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/health_server.c)
  target_link_libraries(signet_core PRIVATE PkgConfig::MHD)
  target_compile_definitions(signet_core PRIVATE SIGNET_HAVE_MHD=1)
else()
  message(STATUS "signet: libmicrohttpd not found; compiling health_server stub (endpoint disabled)")
  target_sources(signet_core PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/health_server_stub.c)
endif()

set(signet_session_exchange_enabled 0)
if (SIGNET_ENABLE_SESSION_EXCHANGE AND TARGET PkgConfig::CURL)
  set(signet_session_exchange_enabled 1)
  target_compile_definitions(signet_core PRIVATE SIGNET_HAVE_CURL=1)
  target_link_libraries(signet_core PRIVATE PkgConfig::CURL)
endif()

if (TARGET PkgConfig::GLIB)
  target_link_libraries(signet_core PUBLIC PkgConfig::GLIB)
endif()

if (TARGET PkgConfig::JSON_GLIB)
  target_link_libraries(signet_core PUBLIC PkgConfig::JSON_GLIB)
endif()

add_executable(signetd ${CMAKE_CURRENT_SOURCE_DIR}/src/signetd_main.c)
target_link_libraries(signetd PRIVATE signet_core)
if(TARGET nostr_nip46_fips)
  target_link_libraries(signetd PRIVATE nostr_nip46_fips)
  target_compile_definitions(signetd PRIVATE SIGNET_ENABLE_FIPS=1)
endif()

target_include_directories(signetd PRIVATE
  ${CMAKE_SOURCE_DIR}/nips/nip11/include
  ${CMAKE_SOURCE_DIR}/nips/nip17/include
)
if (SIGNET_ENABLE_TEST_HOOKS)
  target_compile_definitions(signetd PRIVATE SIGNET_ENABLE_TEST_HOOKS=1)
  target_compile_definitions(signet_core PRIVATE SIGNET_ENABLE_TEST_HOOKS=1)
endif()

add_executable(signetctl ${CMAKE_CURRENT_SOURCE_DIR}/src/signetctl_main.c)
target_link_libraries(signetctl PRIVATE signet_core)
target_include_directories(signetctl PRIVATE ${CMAKE_SOURCE_DIR}/nips/nip19/include)

add_executable(signet-git-credential ${CMAKE_CURRENT_SOURCE_DIR}/src/git_credential_main.c)
target_link_libraries(signet-git-credential PRIVATE signet_core)

include(GNUInstallDirs)
# signetd is a long-running daemon: install under sbin per FHS 3.0.
# signetctl + signet-git-credential are user-facing tools: install under bin.
install(TARGETS signetd
  RUNTIME DESTINATION ${CMAKE_INSTALL_SBINDIR})
install(TARGETS signetctl signet-git-credential
  RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})

if (EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/signet.conf.example)
  install(FILES ${CMAKE_CURRENT_SOURCE_DIR}/signet.conf.example
    DESTINATION ${CMAKE_INSTALL_DATADIR}/nostrc)
endif()

# Tests
if (BUILD_TESTING)
  enable_testing()
  add_subdirectory(tests)
endif()

endif() # SIGNET_ENABLE
