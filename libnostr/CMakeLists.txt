cmake_minimum_required(VERSION 3.16)
project(libnostr)
include("${CMAKE_CURRENT_LIST_DIR}/../cmake/NostrcSanitizers.cmake")

if(NOT COMMAND declare_component_version)
  include("${CMAKE_CURRENT_LIST_DIR}/../cmake/VersionHelpers.cmake")
endif()
option(ENABLE_COMPONENT_VERSIONING "Enable generated component version headers" ON)
declare_component_version(NOSTR 2 7 0)

# Core Nostr library. Provides event types, relays, subscriptions, filters, and utils.
find_library(NSYNC_LIB nsync REQUIRED)
find_path(NSYNC_INCLUDE_DIR nsync.h REQUIRED)

# Include directories
include_directories(include)
include_directories(${NSYNC_INCLUDE_DIR})

# Optional GLib/GObject integration layer.
#
# B11 / D-14 (packaging plan): NOSTR_WITH_GLIB is an EXPLICIT, reproducible
# choice per build. It selects between two ABIs the packaging plan intends to
# ship as separate distro packages in Phase 2:
#   - NOSTR_WITH_GLIB=OFF -> libnostr1        (GLib-free headless ABI)
#   - NOSTR_WITH_GLIB=ON  -> libnostr-glib1   (GLib-integrated ABI)
# The productization of these as two co-installable packages is deferred to
# Phase 2; the pre-phase contract here is only that each ABI is DETERMINISTIC
# for a given flag value -- no silent auto-detection based on what happens to
# be installed on the build host.
option(NOSTR_WITH_GLIB "Enable GLib integration layer in libnostr (fails if requested but unavailable)" ON)
find_package(PkgConfig REQUIRED)
if(NOSTR_WITH_GLIB)
  # REQUIRED (not QUIET): if the caller asked for GLib, missing GLib is a
  # configure-time error, not a silent downgrade.
  pkg_check_modules(GLIB REQUIRED IMPORTED_TARGET glib-2.0>=2.50 gobject-2.0>=2.50)
  add_definitions(-DNOSTR_HAVE_GLIB=1)
endif()
# NOTE: intentionally do NOT `add_definitions(-DNOSTR_HAVE_GLIB=0)` for the OFF
# branch -- public headers check with `#if defined(NOSTR_HAVE_GLIB) && ...`, and
# a defined-but-zero macro would still trigger `#include <glib-object.h>` on
# hosts without GLib on the include path.

# Find the libwebsockets package
pkg_check_modules(LWS REQUIRED libwebsockets)
# Optionally enable websockets support by uncommenting the lines below and
# ensuring libwebsockets is available on the system.
# pkg_check_modules(LWS REQUIRED libwebsockets)
# include_directories(${LWS_INCLUDE_DIRS})

set(LIBNOSTR_SOURCES
  src/timestamp.c
  src/tag.c
  src/event.c
  src/envelope.c
  src/init.c
  src/filter.c
  src/connection.c
  src/relay.c
  src/relay_auth.c
  src/auth_session.c
  src/subscription.c
  src/keys.c
  src/json.c
  src/relay_store.c
  src/utils.c
  src/nostr_json_parse.c
  src/simplepool.c
  src/brown_list.c
  src/secure_buf.c
  src/rate_limiter.c
  src/nostr_log.c
  src/security_limits_runtime.c
  src/storage_registry.c
  src/relay_core.c
  src/relay_limits.c
  # Pluggable storage interface (Phase A: registry + stubs)
  src/store/registry.c
  src/store/store.c
  # Minimal internal crypto for NIP-06 (BIP39/BIP32 subset)
  src/crypto/bip39_wordlist_en.c
  src/crypto/bip39.c
  src/crypto/bip32.c
  # Metrics backend (contains full and no-op implementations gated by NOSTR_ENABLE_METRICS)
  src/metrics.c
  src/metrics_collector.c
)

# Optional metrics instrumentation macro (implementation is always compiled)
option(NOSTR_ENABLE_METRICS "Enable internal metrics instrumentation" OFF)
if(NOSTR_ENABLE_METRICS)
  add_definitions(-DNOSTR_ENABLE_METRICS=1)
endif()

# GI thin wrappers for macros/aliases
# (pointer helpers moved into core utils.c)

# Optional GLib bridge for JSON provider. Gated ONLY on NOSTR_WITH_GLIB so the
# resulting ABI is a deterministic function of the flag (B11/D-14).
if(NOSTR_WITH_GLIB)
  list(APPEND LIBNOSTR_SOURCES src/nostr_json_glib.c)
  # Boxed type registrations
  list(APPEND LIBNOSTR_SOURCES src/nostr_event_boxed.c src/nostr_filter_boxed.c)
  option(NOSTR_EXPERIMENTAL_RELAY_BOXED "Enable experimental Relay GBoxed registration" OFF)
  if(NOSTR_EXPERIMENTAL_RELAY_BOXED)
    list(APPEND LIBNOSTR_SOURCES src/nostr_relay_boxed.c)
  endif()
endif()

set(LIBNOSTR_LIBS ${NSYNC_LIB})
if(NOSTR_WITH_GLIB)
  list(APPEND LIBNOSTR_LIBS ${GLIB_LIBRARIES})
endif()


set(CMAKE_POSITION_INDEPENDENT_CODE ON)

## External vendor integration removed: project uses in-tree minimal BIP39/BIP32.


# Configure public headers.
get_filename_component(_nostrc_cmake_dir "${CMAKE_CURRENT_LIST_DIR}/../cmake" ABSOLUTE)
include("${_nostrc_cmake_dir}/NostrcConfigureProvenance.cmake")
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/include/nostr-config.h.in
               ${CMAKE_CURRENT_BINARY_DIR}/generated/nostr-config.h @ONLY)
nostrc_record_configure_output("${CMAKE_CURRENT_LIST_FILE}"
  "${CMAKE_CURRENT_SOURCE_DIR}/include/nostr-config.h.in"
  "${CMAKE_CURRENT_BINARY_DIR}/generated/nostr-config.h")
set(NOSTR_PUBLIC_VERSION_HEADER
  ${CMAKE_CURRENT_BINARY_DIR}/generated/nostr-version.h)
configure_file(
  ${CMAKE_CURRENT_SOURCE_DIR}/include/nostr/nostr-version.h.in
  ${NOSTR_PUBLIC_VERSION_HEADER}
  @ONLY)

# Library target (named 'nostr' so pkg-config uses -lnostr). Provide 'libnostr' alias for compatibility.
add_library(nostr ${LIBNOSTR_SOURCES})
add_library(libnostr ALIAS nostr)
include("${CMAKE_CURRENT_LIST_DIR}/../cmake/NostrcVisibility.cmake")
nostrc_library_visibility(nostr NOSTR_API nostr-export.h "${CMAKE_INSTALL_INCLUDEDIR}/nostr")
# json.h declares both the core handshake and libjson's public helpers.
target_include_directories(nostr PUBLIC
  $<TARGET_PROPERTY:nostr_json,INTERFACE_INCLUDE_DIRECTORIES>)

# The component declaration uses the public NOSTR_ prefix while the target is
# lowercase. Associate the configured public header and version with the target
# before applying the shared versioning behavior. The SOVERSION bridge below
# is what gives shared builds a real SONAME (libnostr.so.<MAJOR>) -- B1.
set(nostr_VERSION   "${NOSTR_VERSION}")
set(nostr_SOVERSION "${NOSTR_VERSION_MAJOR}")
set_target_properties(nostr PROPERTIES
  COMPONENT_VERSION_HEADER "${NOSTR_PUBLIC_VERSION_HEADER}"
  COMPONENT_VERSION_HEADER_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated"
  COMPONENT_VERSION_HEADER_INSTALL_DIR
    "${CMAKE_INSTALL_INCLUDEDIR}/nostr")
apply_versioning(nostr)

# Optional LTO/IPO and -fno-plt for libnostr
include(CheckIPOSupported)
include(CheckCCompilerFlag)
option(NOSTR_ENABLE_LTO "Enable Link-Time Optimization for libnostr" OFF)
option(NOSTR_ENABLE_FNO_PLT "Add -fno-plt if supported (ELF platforms)" OFF)
if (NOSTR_ENABLE_LTO)
  check_ipo_supported(RESULT nostr_ipo_supported OUTPUT nostr_ipo_msg)
  if (nostr_ipo_supported)
    set_property(TARGET nostr PROPERTY INTERPROCEDURAL_OPTIMIZATION TRUE)
  else()
    check_c_compiler_flag("-flto" HAS_FLTO)
    if (HAS_FLTO)
      target_compile_options(nostr PRIVATE -flto)
      target_link_options(nostr PRIVATE -flto)
    endif()
  endif()
endif()

if (NOSTR_ENABLE_FNO_PLT)
  check_c_compiler_flag("-fno-plt" HAS_FNO_PLT)
  if (HAS_FNO_PLT)
    target_compile_options(nostr PRIVATE -fno-plt)
    target_link_options(nostr PRIVATE -fno-plt)
  endif()
endif()

# Warnings and optional -Werror
option(GO_WARNINGS_AS_ERRORS "Treat warnings as errors" OFF)
target_compile_options(nostr PRIVATE -Wall -Wextra -Wpedantic $<$<BOOL:${GO_WARNINGS_AS_ERRORS}>:-Werror>)

# Link against libgo (concurrency primitives) and libwebsockets if enabled.
target_include_directories(nostr PUBLIC ${LWS_INCLUDE_DIRS})
target_link_directories(nostr PUBLIC ${LWS_LIBRARY_DIRS})
find_package(OpenSSL REQUIRED)
find_library(SECP256K1_LIB NAMES secp256k1 REQUIRED)
# The header as well: libnostr (and NIP modules linking it) include <secp256k1.h>,
# which is off the default include path under Homebrew. Without this the build
# only worked when another dependency happened to add the same prefix.
find_path(SECP256K1_INCLUDE_DIR NAMES secp256k1.h REQUIRED)
target_include_directories(nostr SYSTEM PUBLIC ${SECP256K1_INCLUDE_DIR})
# libnostr uses SSL_CTX APIs (TLS policy), so link both SSL and Crypto
target_link_libraries(nostr PUBLIC ${LWS_LIBRARIES} libgo OpenSSL::SSL OpenSSL::Crypto ${SECP256K1_LIB})
if(WIN32)
  target_link_libraries(nostr PUBLIC ws2_32)
endif()
if(NOSTR_WITH_GLIB)
  target_link_libraries(nostr PUBLIC PkgConfig::GLIB)
endif()

# (Previous external vendor toggles fully removed.)

target_include_directories(nostr
  PUBLIC
  include
  $<BUILD_INTERFACE:${CMAKE_CURRENT_BINARY_DIR}/generated>
  PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src/store
)

if(NOSTR_WITH_GLIB)
  target_compile_definitions(nostr PUBLIC NOSTR_HAVE_GLIB=1)
  target_include_directories(nostr PUBLIC ${GLIB_INCLUDE_DIRS})
endif()
# When NOSTR_WITH_GLIB=OFF the macro must remain UNDEFINED (not defined to 0)
# so downstream `#if defined(NOSTR_HAVE_GLIB)` checks in public headers do the
# right thing.
target_compile_definitions(nostr PUBLIC NOSTR_HAVE_LIBGO=1)

# Optional nostrdb backend (Phase A: flag only; backend implementation added in later phases)
option(LIBNOSTR_WITH_NOSTRDB "Enable nostrdb storage backend" ON)
if(LIBNOSTR_WITH_NOSTRDB)
  target_compile_definitions(nostr PUBLIC LIBNOSTR_WITH_NOSTRDB=1)

  # Vendored nostrdb setup: expect a subdirectory (default: third_party/nostrdb)
  set(LIBNOSTR_NDB_VENDOR_PATH "${CMAKE_SOURCE_DIR}/third_party/nostrdb" CACHE PATH "Path to vendored nostrdb source")

  # Add nostrdb include directories to nostr target BEFORE adding ndb_backend.c
  # This ensures the compiler can find nostrdb.h when compiling the backend source
  target_include_directories(nostr PRIVATE
    "${LIBNOSTR_NDB_VENDOR_PATH}/src"
    "${LIBNOSTR_NDB_VENDOR_PATH}/src/bindings/c"
  )

  # Attach backend sources to the existing target
  target_sources(nostr PRIVATE src/store/nostrdb/ndb_backend.c)
  if(EXISTS "${LIBNOSTR_NDB_VENDOR_PATH}/src/nostrdb.c")
    message(STATUS "libnostr: using vendored nostrdb sources at ${LIBNOSTR_NDB_VENDOR_PATH}")
    # Collect nostrdb core sources and deps
    file(GLOB NDB_CORE_SOURCES
      "${LIBNOSTR_NDB_VENDOR_PATH}/src/*.c"
    )
    # Some optional sources may rely on headers/types not needed for our integration yet.
    # Exclude giftwrap.c for now to avoid build failures stemming from missing local headers.
    list(FILTER NDB_CORE_SOURCES EXCLUDE REGEX ".*/giftwrap\\.c$")
    file(GLOB NDB_BOLT11_SOURCES
      "${LIBNOSTR_NDB_VENDOR_PATH}/src/bolt11/*.c"
    )
    file(GLOB_RECURSE NDB_CCAN_SOURCES
      "${LIBNOSTR_NDB_VENDOR_PATH}/ccan/**/*.c"
    )
    # Exclude CCAN tools and benchmarks
    list(FILTER NDB_CCAN_SOURCES EXCLUDE REGEX ".*/tools/.*")
    list(FILTER NDB_CCAN_SOURCES EXCLUDE REGEX ".*/benchmarks?/.*")
    # Add LMDB sources from vendored deps
    set(NDB_LMDB_SOURCES
      "${LIBNOSTR_NDB_VENDOR_PATH}/deps/lmdb/mdb.c"
      "${LIBNOSTR_NDB_VENDOR_PATH}/deps/lmdb/midl.c"
    )
    # Create a small compatibility shim for talstr.h if the vendored tree doesn't provide it
    set(NDB_COMPAT_DIR "${CMAKE_CURRENT_BINARY_DIR}/nostrdb_compat")
    file(MAKE_DIRECTORY ${NDB_COMPAT_DIR})
    set(NDB_TALSTR_HEADER "${NDB_COMPAT_DIR}/talstr.h")
    if(NOT EXISTS "${LIBNOSTR_NDB_VENDOR_PATH}/src/bolt11/talstr.h")
      configure_file("${_nostrc_cmake_dir}/nostrdb-talstr.h.in"
        "${NDB_TALSTR_HEADER}" COPYONLY)
      nostrc_record_configure_output("${CMAKE_CURRENT_LIST_FILE}"
        "${_nostrc_cmake_dir}/nostrdb-talstr.h.in" "${NDB_TALSTR_HEADER}")
    endif()

    add_library(nostrdb STATIC ${NDB_CORE_SOURCES} ${NDB_LMDB_SOURCES} ${NDB_BOLT11_SOURCES} ${NDB_CCAN_SOURCES})
    target_include_directories(nostrdb PUBLIC
      "${LIBNOSTR_NDB_VENDOR_PATH}/src"
      "${LIBNOSTR_NDB_VENDOR_PATH}/src/bolt11"
      "${LIBNOSTR_NDB_VENDOR_PATH}/ccan"
      "${LIBNOSTR_NDB_VENDOR_PATH}/ccan/ccan"
      "${LIBNOSTR_NDB_VENDOR_PATH}/ccan/ccan/array_size"
      "${LIBNOSTR_NDB_VENDOR_PATH}/ccan/ccan/mem"
      "${LIBNOSTR_NDB_VENDOR_PATH}/ccan/ccan/short_types"
      "${LIBNOSTR_NDB_VENDOR_PATH}/ccan/ccan/crypto/sha256"
      "${LIBNOSTR_NDB_VENDOR_PATH}/ccan/ccan/tal"
      "${LIBNOSTR_NDB_VENDOR_PATH}/ccan/ccan/tal/str"
      "${LIBNOSTR_NDB_VENDOR_PATH}/deps/lmdb"
      "${LIBNOSTR_NDB_VENDOR_PATH}/deps/flatcc/include"
      "${LIBNOSTR_NDB_VENDOR_PATH}/deps/secp256k1/include"
      ${NDB_COMPAT_DIR}
    )
    # Prefer system libsodium for crypto_stream_chacha20_ietf_xor_ic used by NIP-44
    pkg_check_modules(LIBSODIUM REQUIRED IMPORTED_TARGET libsodium)
    target_link_libraries(nostrdb PUBLIC PkgConfig::LIBSODIUM)
    # Threads, flatcc runtime, secp256k1, and Security framework on macOS
    find_package(Threads REQUIRED)
    # Prefer system flatcc runtime to match headers (e.g., Homebrew flatccrt). If not
    # available, fall back to the vendored runtime sources in third_party/nostrdb.
    find_library(FLATCCRT_LIB flatccrt)
    if(FLATCCRT_LIB)
      target_link_libraries(nostrdb PUBLIC Threads::Threads ${SECP256K1_LIB} ${FLATCCRT_LIB})
    else()
      message(STATUS "flatccrt not found on system, using vendored flatcc runtime sources")
      file(GLOB NDB_FLATCC_RUNTIME_SOURCES
        "${LIBNOSTR_NDB_VENDOR_PATH}/deps/flatcc/src/runtime/*.c")
      target_sources(nostrdb PRIVATE ${NDB_FLATCC_RUNTIME_SOURCES})
      target_include_directories(nostrdb PUBLIC "${LIBNOSTR_NDB_VENDOR_PATH}/deps/flatcc/include")
      # Link standard threads and secp256k1; flatcc runtime is pure C and needs no extra libs
      target_link_libraries(nostrdb PUBLIC Threads::Threads ${SECP256K1_LIB})
    endif()
    # Provide a forced include header to reconcile hex API differences between vendored trees
    set(NDB_HEX_COMPAT "${NDB_COMPAT_DIR}/hex_compat.h")
    set(NOSTRDB_HEX_COMPAT_COMMENT
      "/* Preserve original 3-arg function under a new name, then macro-dispatch. */\n")
    configure_file("${_nostrc_cmake_dir}/nostrdb-hex-compat.h.in"
      "${NDB_HEX_COMPAT}" @ONLY)
    nostrc_record_configure_output("${CMAKE_CURRENT_LIST_FILE}"
      "${_nostrc_cmake_dir}/nostrdb-hex-compat.h.in" "${NDB_HEX_COMPAT}")
    unset(NOSTRDB_HEX_COMPAT_COMMENT)
    # Force-include the compatibility header for all nostrdb compilation units
    target_compile_options(nostrdb PRIVATE -include ${NDB_HEX_COMPAT})
    # On Apple SDKs, sprintf is hard-deprecated and triggers warnings in vendored LMDB.
    # Suppress deprecation warnings for this third-party code without altering sources.
    if(APPLE)
      target_compile_options(nostrdb PRIVATE -Wno-deprecated-declarations)
    endif()
    if(APPLE)
      target_link_libraries(nostrdb PUBLIC "-framework Security")
    endif()
    # Link our libnostr against nostrdb
    target_link_libraries(nostr PUBLIC nostrdb)
    if(APPLE AND BUILD_SHARED_LIBS)
      # Mach-O equivalent of ELF --exclude-libs: hide the embedded backend,
      # without changing the archive's visibility for its other consumers.
      target_link_options(nostr PRIVATE "LINKER:-load_hidden,$<TARGET_FILE:nostrdb>")
      if(FLATCCRT_LIB MATCHES "\\.a$")
        target_link_options(nostr PRIVATE "LINKER:-load_hidden,${FLATCCRT_LIB}")
      endif()
    endif()
  else()
    message(WARNING "LIBNOSTR_WITH_NOSTRDB=ON but nostrdb sources not found at ${LIBNOSTR_NDB_VENDOR_PATH}.\n"
                    "Please clone https://github.com/damus-io/nostrdb into third_party/nostrdb or set LIBNOSTR_NDB_VENDOR_PATH.")
  endif()
endif()

# -----------------------------------------------------------------------------
# Tests (CTest). Real regression tests for audited core behavior.
# -----------------------------------------------------------------------------
option(LIBNOSTR_BUILD_TESTS "Build libnostr unit tests" ON)
if(BUILD_TESTING OR LIBNOSTR_BUILD_TESTS)
  set_property(SOURCE
    tests/test_connection_teardown_stress.c
    tests/test_metrics_concurrent.c
    tests/test_misc_audit.c
    tests/test_networking_audit.c
    tests/test_reconnect_same_second.c
    tests/test_relay_auth.c
    tests/test_relay_teardown_leaks.c
    tests/test_simplepool_drain.c
    tests/test_subscription_dispatch.c
    tests/test_subscription_enqueue.c
    tests/test_subscription_initialization.c
    APPEND PROPERTY INCLUDE_DIRECTORIES "${CMAKE_CURRENT_SOURCE_DIR}/../tests/common")
  set(_nostr_internal_test_lib nostr)
  if(BUILD_SHARED_LIBS)
    # Private hooks are not a DLL ABI. These white-box tests use an uninstalled
    # archive of the same sources/options; public-API tests still link the DSO.
    get_target_property(_nostr_test_sources nostr SOURCES)
    add_library(nostr_test_internal STATIC ${_nostr_test_sources})
    target_include_directories(nostr_test_internal PUBLIC
      $<TARGET_PROPERTY:nostr,INCLUDE_DIRECTORIES>)
    target_compile_definitions(nostr_test_internal PUBLIC NOSTR_STATIC_DEFINE
      $<TARGET_PROPERTY:nostr,COMPILE_DEFINITIONS>)
    target_compile_options(nostr_test_internal PRIVATE
      $<TARGET_PROPERTY:nostr,COMPILE_OPTIONS>)
    target_link_directories(nostr_test_internal PUBLIC
      $<TARGET_PROPERTY:nostr,LINK_DIRECTORIES>)
    target_link_libraries(nostr_test_internal PUBLIC
      $<TARGET_PROPERTY:nostr,LINK_LIBRARIES>)
    set_target_properties(nostr_test_internal PROPERTIES C_VISIBILITY_PRESET hidden)
    set(_nostr_internal_test_lib nostr_test_internal)
  endif()
  add_library(nostr_internal_test ALIAS ${_nostr_internal_test_lib})
endif()
if(LIBNOSTR_BUILD_TESTS)
  enable_testing()
  add_executable(test_core_audit tests/test_core_audit.c)
  target_link_libraries(test_core_audit PRIVATE nostr OpenSSL::Crypto ${SECP256K1_LIB})
  target_include_directories(test_core_audit PRIVATE include)
  add_test(NAME libnostr_core_audit COMMAND test_core_audit)

  add_executable(test_parsing_audit tests/test_parsing_audit.c)
  target_link_libraries(test_parsing_audit PRIVATE nostr OpenSSL::Crypto ${SECP256K1_LIB})
  target_include_directories(test_parsing_audit PRIVATE include)
  add_test(NAME libnostr_parsing_audit COMMAND test_parsing_audit)

  add_executable(test_event_validation tests/test_event_validation.c)
  target_link_libraries(test_event_validation PRIVATE nostr OpenSSL::Crypto ${SECP256K1_LIB})
  target_include_directories(test_event_validation PRIVATE include)
  add_test(NAME libnostr_event_validation COMMAND test_event_validation)

  add_executable(test_networking_audit tests/test_networking_audit.c)
  target_link_libraries(test_networking_audit PRIVATE ${_nostr_internal_test_lib} OpenSSL::Crypto ${SECP256K1_LIB})
  target_include_directories(test_networking_audit PRIVATE include src)
  add_test(NAME libnostr_networking_audit COMMAND test_networking_audit)

  # nostrc-prqu.4: subscription dispatch registration + NULL ctx, exercised
  # offline and against an in-process loopback libwebsockets fixture relay.
  find_package(Threads REQUIRED)
  add_executable(test_subscription_dispatch tests/test_subscription_dispatch.c)
  target_link_libraries(test_subscription_dispatch PRIVATE ${_nostr_internal_test_lib} Threads::Threads)
  target_include_directories(test_subscription_dispatch PRIVATE include src)
  add_test(NAME libnostr_subscription_dispatch COMMAND test_subscription_dispatch)
  set_tests_properties(libnostr_subscription_dispatch PROPERTIES TIMEOUT 60)
  add_test(NAME libnostr_pool_config_concurrent COMMAND test_subscription_dispatch pool-config)
  set_tests_properties(libnostr_pool_config_concurrent PROPERTIES TIMEOUT 60 LABELS "libnostr;pool")
  if(COMMAND nostrc_describe_test)
    nostrc_describe_test(libnostr_pool_config_concurrent OWNER libnostr TARGETS test_subscription_dispatch)
  endif()

  # Deterministically poison private malloc storage before the real constructor.
  add_executable(test_subscription_enqueue tests/test_subscription_enqueue.c)
  target_link_libraries(test_subscription_enqueue PRIVATE ${_nostr_internal_test_lib} Threads::Threads)
  target_include_directories(test_subscription_enqueue PRIVATE include src)
  add_test(NAME libnostr_subscription_enqueue COMMAND test_subscription_enqueue)
  set_tests_properties(libnostr_subscription_enqueue PROPERTIES TIMEOUT 30)
  if(COMMAND nostrc_describe_test)
    nostrc_describe_test(libnostr_subscription_enqueue OWNER libnostr TARGETS test_subscription_enqueue)
  endif()

  add_executable(test_subscription_initialization tests/test_subscription_initialization.c)
  target_link_libraries(test_subscription_initialization PRIVATE ${_nostr_internal_test_lib} Threads::Threads)
  target_include_directories(test_subscription_initialization PRIVATE include src)
  foreach(_case direct prepared shutdown)
    add_test(NAME libnostr_subscription_initialization_${_case} COMMAND test_subscription_initialization ${_case})
    set_tests_properties(libnostr_subscription_initialization_${_case} PROPERTIES TIMEOUT 30)
    if(COMMAND nostrc_describe_test)
      nostrc_describe_test(libnostr_subscription_initialization_${_case} OWNER libnostr TARGETS test_subscription_initialization)
    endif()
  endforeach()

  # Native producers + deterministic consumer barriers and real pool worker; no sleeps/network.
  add_executable(test_simplepool_drain tests/test_simplepool_drain.c)
  target_link_libraries(test_simplepool_drain PRIVATE ${_nostr_internal_test_lib} Threads::Threads)
  target_include_directories(test_simplepool_drain PRIVATE include src)
  foreach(_case budget eose-race closed-race eose-backlog closed-backlog worker-eose worker-closed
      batch stop-selected query-event query-eose query-closed query-event-eose live-eose
      wire-eose-queued wire-eose-mid-drain wire-eose-backlog-queued wire-eose-backlog-mid-drain
      wire-closed-mid-drain mixed-fences closed-refire refire-queued refire-inflight
      cancel-backlog retained-notify public-channels queue-full collector-ids)
    add_test(NAME libnostr_simplepool_drain_${_case} COMMAND test_simplepool_drain ${_case})
    set_tests_properties(libnostr_simplepool_drain_${_case} PROPERTIES TIMEOUT 30)
    if(COMMAND nostrc_describe_test)
      nostrc_describe_test(libnostr_simplepool_drain_${_case} OWNER libnostr TARGETS test_simplepool_drain)
    endif()
  endforeach()

  add_executable(test_reconnect_same_second tests/test_reconnect_same_second.c)
  target_link_libraries(test_reconnect_same_second PRIVATE ${_nostr_internal_test_lib} Threads::Threads)
  target_include_directories(test_reconnect_same_second PRIVATE include src)
  add_test(NAME libnostr_reconnect_same_second COMMAND test_reconnect_same_second)
  set_tests_properties(libnostr_reconnect_same_second PROPERTIES TIMEOUT 60)
  # The Signet test tree registers these when present, to match its Meson
  # suite. Keep the regressions runnable in a libnostr-only configuration.
  if(NOT BUILD_TESTING OR NOT SIGNET_ENABLE OR NOT EXISTS "${CMAKE_SOURCE_DIR}/signet/CMakeLists.txt")
    add_test(NAME libnostr_queue_overflow COMMAND test_reconnect_same_second overflow)
    add_test(NAME libnostr_rx_backpressure COMMAND test_reconnect_same_second backpressure)
    set_tests_properties(libnostr_queue_overflow libnostr_rx_backpressure PROPERTIES
      TIMEOUT 45 LABELS "libnostr;integration")
  endif()

  # nostrc-7i6w: NIP-42 session and pool CLOSED recovery against a private
  # in-process AUTH-required relay (loopback libwebsockets). No public relays.
  add_executable(test_relay_auth tests/test_relay_auth.c)
  target_link_libraries(test_relay_auth PRIVATE ${_nostr_internal_test_lib} Threads::Threads)
  target_include_directories(test_relay_auth PRIVATE include src ../Testing/include)
  foreach(_case accept reject-hold cancel legacy unanswered admission pool-auth pool-reject pool-refused
      pool-handrolled pool-reconnect pool-blocked pool-backoff handles handle-held-close
      handle-close-race handle-self-close handle-backoff-snapshot publish-cancel publish-cancel-race
      reconnect-policy-bounds reconnect-policy-wake reconnect-policy-pool-wake
      handle-reconnect-filters handle-auth-filters handle-wire-dedup)
    add_test(NAME libnostr_relay_auth_${_case} COMMAND test_relay_auth ${_case})
    set_tests_properties(libnostr_relay_auth_${_case} PROPERTIES TIMEOUT 60 LABELS "libnostr;pool;auth")
    if(COMMAND nostrc_describe_test)
      nostrc_describe_test(libnostr_relay_auth_${_case} OWNER libnostr TARGETS test_relay_auth)
    endif()
  endforeach()

  # nostrc-090as: the transport-neutral NIP-42 session (no sockets).
  add_executable(test_auth_session tests/test_auth_session.c)
  target_link_libraries(test_auth_session PRIVATE nostr)
  target_include_directories(test_auth_session PRIVATE include)
  add_test(NAME libnostr_auth_session COMMAND test_auth_session)
  set_tests_properties(libnostr_auth_session PROPERTIES TIMEOUT 30 LABELS "libnostr;auth")
  if(COMMAND nostrc_describe_test)
    nostrc_describe_test(libnostr_auth_session OWNER libnostr TARGETS test_auth_session)
  endif()

  add_executable(test_publish_cancel tests/test_publish_cancel.c)
  target_link_libraries(test_publish_cancel PRIVATE ${_nostr_internal_test_lib} Threads::Threads)
  target_include_directories(test_publish_cancel PRIVATE include src)
  foreach(_case admission accepted rejected disconnect)
    add_test(NAME libnostr_publish_cancel_${_case} COMMAND test_publish_cancel ${_case})
    set_tests_properties(libnostr_publish_cancel_${_case} PROPERTIES TIMEOUT 30 LABELS "libnostr;publish")
    if(COMMAND nostrc_describe_test)
      nostrc_describe_test(libnostr_publish_cancel_${_case} OWNER libnostr TARGETS test_publish_cancel)
    endif()
  endforeach()

  find_package(Python3 REQUIRED COMPONENTS Interpreter)
  add_executable(test_relay_handshake tests/test_relay_handshake.c)
  target_link_libraries(test_relay_handshake PRIVATE nostr Threads::Threads)
  target_include_directories(test_relay_handshake PRIVATE include)
  add_test(NAME libnostr_relay_handshake
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/relay_handshake_fixture.py"
            $<TARGET_FILE:test_relay_handshake>)
  set_tests_properties(libnostr_relay_handshake PROPERTIES TIMEOUT 40 LABELS "libnostr;integration")

  # nostrc-flp7: a callback's user data outlives every call already in
  # progress when the callback is replaced or removed. Offline.
  add_executable(test_relay_callback_lifetime tests/test_relay_callback_lifetime.c)
  target_link_libraries(test_relay_callback_lifetime PRIVATE ${_nostr_internal_test_lib} Threads::Threads)
  target_include_directories(test_relay_callback_lifetime PRIVATE include src)
  add_test(NAME libnostr_relay_callback_lifetime COMMAND test_relay_callback_lifetime)
  set_tests_properties(libnostr_relay_callback_lifetime PROPERTIES TIMEOUT 60)

  # nostrc-xbso: a write the relay never sends (it could not queue, or was
  # still queued when the relay was freed) is answered and releases the
  # writer's reference on its answer channel. Offline.
  add_executable(test_relay_write_unsent tests/test_relay_write_unsent.c)
  target_link_libraries(test_relay_write_unsent PRIVATE ${_nostr_internal_test_lib} Threads::Threads)
  target_include_directories(test_relay_write_unsent PRIVATE include src)
  add_test(NAME libnostr_relay_write_unsent COMMAND test_relay_write_unsent)
  set_tests_properties(libnostr_relay_write_unsent PROPERTIES TIMEOUT 60)

  # nostrc-xfjg, nostrc-vpha, nostrc-xbso, nostrc-jw23: what a relay leaves
  # behind in each teardown order (a reconnect, frames never written, ...),
  # against loopback servers. Its leaks show under LeakSanitizer: the target
  # and test share one name so groundhog-ci.yml's sanitizer job can list it.
  add_executable(test_relay_teardown_leaks tests/test_relay_teardown_leaks.c)
  target_link_libraries(test_relay_teardown_leaks PRIVATE ${_nostr_internal_test_lib} Threads::Threads)
  target_include_directories(test_relay_teardown_leaks PRIVATE include src)
  add_test(NAME test_relay_teardown_leaks COMMAND test_relay_teardown_leaks)
  set_tests_properties(test_relay_teardown_leaks PROPERTIES TIMEOUT 60)

  # nostrc-flp7: concurrent failing dials and teardowns on the libwebsockets
  # service thread (hosted crash in __lws_sul_insert <- lws_service).
  add_executable(test_connection_teardown_stress tests/test_connection_teardown_stress.c)
  target_link_libraries(test_connection_teardown_stress PRIVATE nostr Threads::Threads)
  target_include_directories(test_connection_teardown_stress PRIVATE include src)
  if(WIN32)
    target_link_libraries(test_relay_teardown_leaks PRIVATE ws2_32)
    target_link_libraries(test_connection_teardown_stress PRIVATE ws2_32)
  endif()
  add_test(NAME libnostr_connection_teardown_stress COMMAND test_connection_teardown_stress)
  set_tests_properties(libnostr_connection_teardown_stress PROPERTIES TIMEOUT 120)

  # nostrc-wrssm: a close the service thread never took still frees its WSI
  # at nostr_connection_shutdown(), including a socketless one between DNS
  # retries. The leak shows under LeakSanitizer. Linux only: the test
  # interposes getaddrinfo() from the executable (ELF symbol interposition).
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_executable(test_connection_shutdown_close tests/test_connection_shutdown_close.c)
    target_link_libraries(test_connection_shutdown_close PRIVATE ${_nostr_internal_test_lib}
      Threads::Threads ${CMAKE_DL_LIBS})
    target_include_directories(test_connection_shutdown_close PRIVATE include src)
    add_test(NAME libnostr_connection_shutdown_close COMMAND test_connection_shutdown_close)
    set_tests_properties(libnostr_connection_shutdown_close PROPERTIES TIMEOUT 30 LABELS "libnostr")
  endif()

  # nostrc-pnc7: explicit "limit":0 is preserved through parse/serialize/REQ.
  add_executable(test_filter_limit_zero tests/test_filter_limit_zero.c)
  target_link_libraries(test_filter_limit_zero PRIVATE nostr)
  target_include_directories(test_filter_limit_zero PRIVATE include)
  add_test(NAME libnostr_filter_limit_zero COMMAND test_filter_limit_zero)

  # The two-store transaction-scoping test exercises the nostrdb backend, so it
  # is only meaningful (and only links to something useful) when that backend is
  # compiled in. Skip it for nostrdb-OFF configurations.
  if(LIBNOSTR_WITH_NOSTRDB)
    add_executable(test_store_txn_audit tests/test_store_txn_audit.c)
    target_link_libraries(test_store_txn_audit PRIVATE nostr OpenSSL::Crypto ${SECP256K1_LIB})
    target_include_directories(test_store_txn_audit PRIVATE include)
    add_test(NAME libnostr_store_txn_audit COMMAND test_store_txn_audit)
  endif()

  find_package(Threads REQUIRED)
  add_executable(test_crypto_audit tests/test_crypto_audit.c)
  target_link_libraries(test_crypto_audit PRIVATE nostr OpenSSL::Crypto ${SECP256K1_LIB} Threads::Threads)
  target_include_directories(test_crypto_audit PRIVATE include)
  add_test(NAME libnostr_crypto_audit COMMAND test_crypto_audit)

  # Observability + misc robustness (nostrc-lc7, nostrc-dui).
  # Compiles the sources under test directly with NOSTR_ENABLE_METRICS=1 so the
  # real metrics/collector paths are exercised (the library defaults metrics OFF).
  # These four TUs only depend on libc + pthreads, so no libnostr link is needed
  # (and linking it would duplicate the metrics symbols).
  add_executable(test_misc_audit
    tests/test_misc_audit.c
    src/metrics.c
    src/metrics_collector.c
    src/security_limits_runtime.c
    src/storage_registry.c)
  target_compile_definitions(test_misc_audit PRIVATE NOSTR_ENABLE_METRICS=1)
  target_include_directories(test_misc_audit PRIVATE include)
  target_link_libraries(test_misc_audit PRIVATE Threads::Threads)
  add_test(NAME libnostr_misc_audit COMMAND test_misc_audit)

  # Exercise the same private cache helper as relay/connection with both backends.
  foreach(_metrics_enabled 0 1)
    set(_metrics_target test_metrics_concurrent_${_metrics_enabled})
    add_executable(${_metrics_target} tests/test_metrics_concurrent.c src/metrics.c)
    target_compile_definitions(${_metrics_target} PRIVATE NOSTR_ENABLE_METRICS=${_metrics_enabled} NOSTR_STATIC_DEFINE)
    target_include_directories(${_metrics_target} PRIVATE include src "${CMAKE_CURRENT_BINARY_DIR}/include")
    target_link_libraries(${_metrics_target} PRIVATE Threads::Threads)
    apply_warnings(${_metrics_target})
    add_test(NAME libnostr_metrics_concurrent_${_metrics_enabled} COMMAND ${_metrics_target})
    set_tests_properties(libnostr_metrics_concurrent_${_metrics_enabled} PROPERTIES TIMEOUT 30)
  endforeach()
endif()

# Install rules
include(GNUInstallDirs)
install(TARGETS nostr
  ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
  LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
  RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)
install(DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/include/
  DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/nostr
  FILES_MATCHING PATTERN "*.h" PATTERN "nostr-config.h.in" EXCLUDE PATTERN "nostr-pointer.h" EXCLUDE
  PATTERN "nostrc-profile-guard.h" EXCLUDE)
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/generated/nostr-config.h
  DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/nostr)

# Recurse only through nostrc packages. External implementation dependencies
# use their ordinary shared flags, privately for static consumers of libnostr.
include("${CMAKE_CURRENT_LIST_DIR}/../cmake/NostrcPkgConfig.cmake")
nostrc_pkg_config_shared(_core libwebsockets openssl libsecp256k1)
set(NOSTR_PKG_LIBS_PUBLIC "")
set(NOSTR_PKG_CFLAGS "-DNOSTR_HAVE_LIBGO=1")
if(NOSTR_WITH_GLIB)
  nostrc_pkg_config_shared(_glib "glib-2.0 >= 2.50" "gobject-2.0 >= 2.50")
  set(NOSTR_PKG_LIBS_PUBLIC "${_glib_LIBS}")
  string(APPEND NOSTR_PKG_CFLAGS " -DNOSTR_HAVE_GLIB=1 ${_glib_CFLAGS}")
endif()
get_target_property(_nostr_type nostr TYPE)
if(_nostr_type STREQUAL "STATIC_LIBRARY")
  string(APPEND NOSTR_PKG_CFLAGS " -DNOSTR_STATIC_DEFINE")
endif()
set(NOSTR_PKG_LIBS_PRIVATE "")
if(LIBNOSTR_WITH_NOSTRDB AND TARGET nostrdb)
  # Keep the backend an implementation detail: no raw nostrdb headers or
  # public package, but the archive must exist for installed static consumers.
  install(FILES "$<TARGET_FILE:nostrdb>"
    DESTINATION ${CMAKE_INSTALL_LIBDIR}
    RENAME "${CMAKE_STATIC_LIBRARY_PREFIX}nostr-ndb-private${CMAKE_STATIC_LIBRARY_SUFFIX}")
  set(NOSTR_PKG_LIBS_PRIVATE "-lnostr-ndb-private")
  nostrc_pkg_config_shared(_ndb libsodium)
  string(APPEND NOSTR_PKG_LIBS_PRIVATE " ${_ndb_LIBS}")
  if(FLATCCRT_LIB)
    get_filename_component(_nostr_flatcc_libdir "${FLATCCRT_LIB}" DIRECTORY)
    string(APPEND NOSTR_PKG_LIBS_PRIVATE " -L\"${_nostr_flatcc_libdir}\" -lflatccrt")
  endif()
  if(APPLE)
    string(APPEND NOSTR_PKG_LIBS_PRIVATE " -framework Security")
  endif()
endif()
string(APPEND NOSTR_PKG_LIBS_PRIVATE " ${_core_LIBS}")
if(WIN32)
  string(APPEND NOSTR_PKG_LIBS_PRIVATE " -lws2_32")
endif()
# Derive the prefix from the installed .pc, including multiarch lib directories.
# This also honors cmake --install --prefix instead of baking the build prefix.
file(RELATIVE_PATH LIBNOSTR_PC_PREFIX_RELATIVE
  "${CMAKE_INSTALL_FULL_LIBDIR}/pkgconfig" "${CMAKE_INSTALL_PREFIX}")
set(LIBNOSTR_PC_LIBDIR "${CMAKE_INSTALL_LIBDIR}")
if(NOT IS_ABSOLUTE "${LIBNOSTR_PC_LIBDIR}")
  set(LIBNOSTR_PC_LIBDIR "\${exec_prefix}/${LIBNOSTR_PC_LIBDIR}")
endif()
set(LIBNOSTR_PC_INCLUDEDIR "${CMAKE_INSTALL_INCLUDEDIR}")
if(NOT IS_ABSOLUTE "${LIBNOSTR_PC_INCLUDEDIR}")
  set(LIBNOSTR_PC_INCLUDEDIR "\${prefix}/${LIBNOSTR_PC_INCLUDEDIR}")
endif()
set(NOSTR_PKGCONF ${CMAKE_CURRENT_BINARY_DIR}/nostr.pc)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/libnostr.pc.in ${NOSTR_PKGCONF} @ONLY)
install(FILES ${NOSTR_PKGCONF} DESTINATION ${CMAKE_INSTALL_LIBDIR}/pkgconfig)

if(COMMAND nostrc_describe_test)
  foreach(_pair
      "libnostr_core_audit|test_core_audit" "libnostr_parsing_audit|test_parsing_audit"
      "libnostr_event_validation|test_event_validation" "libnostr_networking_audit|test_networking_audit"
      "libnostr_subscription_dispatch|test_subscription_dispatch"
      "libnostr_reconnect_same_second|test_reconnect_same_second"
      "libnostr_queue_overflow|test_reconnect_same_second"
      "libnostr_rx_backpressure|test_reconnect_same_second"
      "libnostr_relay_handshake|test_relay_handshake"
      "libnostr_relay_callback_lifetime|test_relay_callback_lifetime"
      "libnostr_relay_write_unsent|test_relay_write_unsent"
      "test_relay_teardown_leaks|test_relay_teardown_leaks"
      "libnostr_connection_teardown_stress|test_connection_teardown_stress"
      "libnostr_filter_limit_zero|test_filter_limit_zero"
      "libnostr_store_txn_audit|test_store_txn_audit"
      "libnostr_crypto_audit|test_crypto_audit" "libnostr_misc_audit|test_misc_audit"
      "libnostr_metrics_concurrent_0|test_metrics_concurrent_0"
      "libnostr_metrics_concurrent_1|test_metrics_concurrent_1")
    string(REPLACE "|" ";" _pair "${_pair}")
    list(GET _pair 0 _test)
    list(GET _pair 1 _target)
    if(TEST "${_test}")
      nostrc_describe_test("${_test}" OWNER libnostr TARGETS "${_target}")
    endif()
  endforeach()
endif()
