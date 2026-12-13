cmake_minimum_required(VERSION 3.22)
project(nostrc C)
# fipsd's CoreBluetooth agent (fipsd/src/ble-agent/*.m) is Objective-C. CMake
# needs the language enabled in the top-level scope for the generate step to
# have the OBJC rule variables, not only in the directory that adds the target.
if(APPLE)
  enable_language(OBJC)
endif()
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

list(APPEND CMAKE_MODULE_PATH "${CMAKE_SOURCE_DIR}/cmake")
include(VersionHelpers)
include(NostrcTestInventory)
option(ENABLE_COMPONENT_VERSIONING "Enable generated component version headers" ON)

# Resolve nsync once for the whole tree: prefer the system copy when
# available, otherwise build the vendored submodule under third_party/nsync.
# Exposes the ``nostrc::nsync`` INTERFACE target plus NSYNC_LIB / NSYNC_INCLUDE_DIR
# for legacy call sites.  See cmake/FindOrVendorNsync.cmake (nostrc-dd5y).
include(FindOrVendorNsync)

# =============================================================================
# Windows/MinGW: Allow multiple definitions to resolve DLL import conflicts
# =============================================================================
# On Windows, libnostr_json.dll re-exports symbols from libnostr.a.  Targets
# that transitively link both get duplicate definitions.  This is harmless
# (identical code) but the MinGW linker errors by default.
if(WIN32)
  add_link_options("-Wl,--allow-multiple-definition")
endif()

# =============================================================================
# macOS: Configure OpenSSL paths for package manager installations
# =============================================================================
# On macOS, OpenSSL is typically installed via Homebrew or MacPorts and is not
# in the default CMake search paths. We detect the package manager prefix
# dynamically to avoid hard-coded paths.
if(APPLE)
  # Detect Homebrew prefix dynamically (works for ARM and Intel)
  set(_brew_prefix "")
  find_program(_brew_exe brew)
  if(_brew_exe)
    execute_process(
      COMMAND ${_brew_exe} --prefix
      OUTPUT_VARIABLE _brew_prefix
      OUTPUT_STRIP_TRAILING_WHITESPACE
      ERROR_QUIET)
  endif()

  set(_openssl_found FALSE)

  # Build candidate list from Homebrew (dynamic prefix) and MacPorts
  include(NostrcMacOSOpenSSL)
  nostrc_macos_lws_openssl_root(_lws_openssl_root)
  set(_openssl_candidates "${_lws_openssl_root}")
  if(_brew_prefix)
    list(APPEND _openssl_candidates
      "${_brew_prefix}/opt/openssl@4"
      "${_brew_prefix}/opt/openssl@3"
      "${_brew_prefix}/opt/openssl@1.1"
      "${_brew_prefix}/opt/openssl")
  endif()
  # MacPorts
  list(APPEND _openssl_candidates "/opt/local")

  foreach(_openssl_path ${_openssl_candidates})
    if(EXISTS "${_openssl_path}/include/openssl/ssl.h" AND NOT _openssl_found)
      set(OPENSSL_ROOT_DIR "${_openssl_path}" CACHE PATH "OpenSSL root directory" FORCE)
      set(OPENSSL_INCLUDE_DIR "${_openssl_path}/include" CACHE PATH "OpenSSL include directory" FORCE)
      set(_openssl_found TRUE)
    endif()
  endforeach()
  unset(_openssl_path)
  unset(_openssl_candidates)

  if(_openssl_found)
    message(STATUS "macOS: Using OpenSSL from ${OPENSSL_ROOT_DIR}")
    set(ENV{PKG_CONFIG_PATH} "${OPENSSL_ROOT_DIR}/lib/pkgconfig:$ENV{PKG_CONFIG_PATH}")
  else()
    message(WARNING "macOS: OpenSSL not found. "
                    "Install with: brew install openssl@3  (or: sudo port install openssl)")
  endif()
  unset(_openssl_found)
  unset(_brew_prefix)
  unset(_brew_exe)
endif()

# =============================================================================
# Find OpenSSL early so imported targets are available to all subdirectories
# =============================================================================
# This creates OpenSSL::SSL and OpenSSL::Crypto imported targets that can be
# used by all subdirectories without needing individual find_package calls.
find_package(OpenSSL REQUIRED)
if(APPLE AND _lws_openssl_root)
  file(REAL_PATH "${_lws_openssl_root}/lib" _lws_openssl_libdir)
  file(REAL_PATH "${OPENSSL_SSL_LIBRARY}" _nostrc_ssl_library)
  get_filename_component(_nostrc_ssl_libdir "${_nostrc_ssl_library}" DIRECTORY)
  if(NOT _nostrc_ssl_libdir STREQUAL _lws_openssl_libdir)
    message(FATAL_ERROR "OpenSSL ABI mismatch: libwebsockets uses ${_lws_openssl_root}, "
      "but libnostr resolves ${OPENSSL_SSL_LIBRARY}. Clear the OpenSSL CMake cache "
      "and configure against the matching libwebsockets/OpenSSL installation.")
  endif()
  unset(_lws_openssl_root)
  unset(_lws_openssl_libdir)
  unset(_nostrc_ssl_library)
  unset(_nostrc_ssl_libdir)
endif()
if(OpenSSL_FOUND)
  message(STATUS "Found OpenSSL ${OPENSSL_VERSION} at ${OPENSSL_INCLUDE_DIR}")
  message(STATUS "  OpenSSL::SSL library: ${OPENSSL_SSL_LIBRARY}")
  message(STATUS "  OpenSSL::Crypto library: ${OPENSSL_CRYPTO_LIBRARY}")
else()
  message(FATAL_ERROR "OpenSSL not found. On macOS, install with: brew install openssl@3")
endif()

# =============================================================================
# macOS: Check for stale Homebrew pkg-config paths
# =============================================================================
# After Homebrew upgrades, pkg-config may reference old Cellar paths that no
# longer exist. This causes CMake errors when importing PkgConfig targets.
if(APPLE)
  find_package(PkgConfig QUIET)
  if(PKG_CONFIG_FOUND)
    # Match any Homebrew Cellar path (ARM: /opt/homebrew, Intel: /usr/local)
    foreach(_pkg libadwaita-1 libsoup-3.0 glib-2.0)
      execute_process(
        COMMAND ${PKG_CONFIG_EXECUTABLE} --cflags ${_pkg}
        OUTPUT_VARIABLE _pkg_cflags
        ERROR_QUIET
        OUTPUT_STRIP_TRAILING_WHITESPACE
      )
      if(_pkg_cflags MATCHES "(/opt/homebrew|/usr/local)/Cellar/[^/]+/[0-9]+\\.[0-9]+\\.[0-9]+")
        string(REGEX MATCH "(/opt/homebrew|/usr/local)/Cellar/[^/]+/[0-9]+\\.[0-9]+\\.[0-9]+" _cellar_path "${_pkg_cflags}")
        if(NOT EXISTS "${_cellar_path}")
          message(WARNING
            "pkg-config for ${_pkg} references non-existent path: ${_cellar_path}\n"
            "This is likely caused by a Homebrew upgrade leaving stale pkg-config files.\n"
            "To fix, run: brew cleanup && brew reinstall ${_pkg}")
        endif()
      endif()
    endforeach()
    unset(_pkg)
    unset(_pkg_cflags)
    unset(_cellar_path)
  endif()
endif()
# Global toggles to make instrumentation builds reproducible from the root
option(GNOSTR_ENABLE_ASAN "Enable AddressSanitizer (with leak detection) for the entire workspace" OFF)
option(GNOSTR_ENABLE_UBSAN "Enable UndefinedBehaviorSanitizer for the entire workspace" OFF)
option(GNOSTR_ENABLE_TSAN "Enable ThreadSanitizer for the entire workspace" OFF)
option(GNOSTR_ENABLE_PROFILING_FLAGS "Force -g and -fno-omit-frame-pointer across all targets" OFF)

# Propagate sanitizer requests to subprojects and normalize SANITIZE cache entry
set(SANITIZE "" CACHE STRING "Comma-separated list of sanitizers (address,undefined,thread)")
set(_gnostr_requested_sanitizers "")

if(GNOSTR_ENABLE_TSAN)
  list(APPEND _gnostr_requested_sanitizers thread)
  set(GO_ENABLE_TSAN ON CACHE BOOL "Enable ThreadSanitizer runtime in libgo/libnostr" FORCE)
endif()

if(GNOSTR_ENABLE_ASAN)
  list(APPEND _gnostr_requested_sanitizers address)
  set(GO_ENABLE_ASAN ON CACHE BOOL "Enable AddressSanitizer runtime in libgo/libnostr" FORCE)
endif()

if(GNOSTR_ENABLE_UBSAN)
  list(APPEND _gnostr_requested_sanitizers undefined)
  set(GO_ENABLE_UBSAN ON CACHE BOOL "Enable UndefinedBehaviorSanitizer runtime in libgo/libnostr" FORCE)
endif()

if(_gnostr_requested_sanitizers)
  list(REMOVE_DUPLICATES _gnostr_requested_sanitizers)
  string(JOIN "," _gnostr_sanitizer_csv ${_gnostr_requested_sanitizers})
  if(SANITIZE)
    set(SANITIZE "${SANITIZE},${_gnostr_sanitizer_csv}" CACHE STRING "Comma-separated list of sanitizers (address,undefined,thread)" FORCE)
  else()
    set(SANITIZE "${_gnostr_sanitizer_csv}" CACHE STRING "Comma-separated list of sanitizers (address,undefined,thread)" FORCE)
  endif()
endif()

unset(_gnostr_requested_sanitizers)
unset(_gnostr_sanitizer_csv)

if(GNOSTR_ENABLE_PROFILING_FLAGS)
  add_compile_options(-g -fno-omit-frame-pointer)
endif()

if(SANITIZE)
  string(REPLACE "," ";" SANITIZE_LIST "${SANITIZE}")
  foreach(sanitizer ${SANITIZE_LIST})
    if(sanitizer STREQUAL "address")
      add_compile_options(-fsanitize=address -fno-omit-frame-pointer)
      add_link_options(-fsanitize=address)
    elseif(sanitizer STREQUAL "undefined")
      add_compile_options(-fsanitize=undefined -fno-omit-frame-pointer)
      add_link_options(-fsanitize=undefined)
    elseif(sanitizer STREQUAL "thread")
      add_compile_options(-fsanitize=thread -fno-omit-frame-pointer)
      add_link_options(-fsanitize=thread)
      set(GO_ENABLE_TSAN ON CACHE BOOL "Enable TSAN mode in libgo" FORCE)
    endif()
  endforeach()
endif()

# Optional nostr-homed component. All deployable subfeatures remain opt-in.
option(ENABLE_NOSTR_HOMED "Configure opt-in nostr-homed components" OFF)

# Feature toggles
option(WITH_NOSTRDB "Build nostrdb storage component" ON)

# Subprojects
if (WITH_NOSTRDB)
  if (EXISTS ${CMAKE_SOURCE_DIR}/components/nostrdb/CMakeLists.txt)
    add_subdirectory(components/nostrdb)
  endif()
endif()

# Under ThreadSanitizer, prefer lock-based channel try paths to reduce races seen by TSAN
if (GO_ENABLE_TSAN)
  add_compile_definitions(NOSTR_CHANNEL_ATOMIC_TRY=0)
endif()

# Define testing before application subdirectories so their local security tests
# can register with CTest.
option(BUILD_TESTING "Build the testing tree" ON)
option(SIGNET_ENABLE "Build Signet NIP-46 bunker service (signetd + signetctl)" ON)
enable_testing()
if(BUILD_TESTING)
  find_package(Python3 COMPONENTS Interpreter REQUIRED)
  execute_process(
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/scripts/check-gui-test-gdk-frame.py"
            --root "${CMAKE_SOURCE_DIR}"
    RESULT_VARIABLE _gui_frame_check_result
    OUTPUT_VARIABLE _gui_frame_check_output
    ERROR_VARIABLE _gui_frame_check_error)
  if(NOT _gui_frame_check_result EQUAL 0)
    message(FATAL_ERROR "GUI GDK frame tolerance check failed:
${_gui_frame_check_output}${_gui_frame_check_error}")
  endif()
endif()

# Global hardening flags (GCC/Clang); keep portable and avoid breaking MSVC
if (CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
  add_compile_options(-fstack-protector-strong -fno-strict-aliasing)
  # _FORTIFY_SOURCE is incompatible with sanitizers (ASAN sets it to 0)
  # Only add when not using sanitizers to avoid macro redefinition errors.
  # Also skip when the distro build environment (e.g. Debian's
  # dpkg-buildflags hardening) already puts -D_FORTIFY_SOURCE=<n> in
  # CFLAGS/CPPFLAGS; a duplicate -D_FORTIFY_SOURCE=2 then triggers a
  # `-Werror` `"_FORTIFY_SOURCE" redefined` diagnostic in targets
  # compiled with -Werror (auth_core, nip55l_glib, ...).
  set(_nostr_env_cflags "$ENV{CFLAGS} $ENV{CPPFLAGS} $ENV{DEB_CFLAGS} $ENV{DEB_CPPFLAGS}")
  string(FIND "${_nostr_env_cflags}" "_FORTIFY_SOURCE" _nostr_fortify_pos)
  if (NOT (GO_ENABLE_ASAN OR GO_ENABLE_UBSAN OR GO_ENABLE_TSAN) AND _nostr_fortify_pos EQUAL -1)
    add_compile_options(-D_FORTIFY_SOURCE=2)
  endif()
  # Position independent for shared libs
  set(CMAKE_POSITION_INDEPENDENT_CODE ON)
  if (UNIX AND NOT APPLE)
    # ELF linker hardening for all targets
    add_link_options(-Wl,-z,relro -Wl,-z,now -Wl,-z,noexecstack)
  endif()
endif()
 

# Top-level build for the nostrc monorepo.
# This project builds multiple libraries:
#  - libgo: Go-like concurrency primitives in C (channels, contexts, etc.)
#  - libnostr: Core Nostr protocol types and helpers
#  - libjson: JSON interop layer based on jansson
# It also configures tests under `tests/` via CTest.

# Options to enable/disable NIPs and NSON
# Toggle optional NSON support (custom serialization). When ON, the `nson/` subdir
# may be built and linked by consumers that need it.
option(ENABLE_NSON "Enable NSON compilation" OFF)

# (enable_testing already called at the top)

# Sanitizer helper (Debug builds)
function(apply_sanitizers target)
  # A static archive has no link step of its own: its consumers must select
  # the compiler's sanitizer runtime when they link the instrumented objects.
  get_target_property(_type ${target} TYPE)
  set(_link_scope PRIVATE)
  if(_type STREQUAL "STATIC_LIBRARY")
    set(_link_scope PUBLIC)
  endif()
  # Always honor GO_ENABLE_* toggles regardless of build type so CI (which may
  # use RelWithDebInfo) still links sanitizer DSOs for executables.
  # -fsanitize=* on the link line selects the compiler's own runtime. Never name
  # tsan/asan/ubsan libraries explicitly: under Clang that adds GCC's shared
  # runtime beside Clang's static one, and two TSan runtimes crash at startup.
  if (GO_ENABLE_TSAN)
    target_compile_options(${target} PRIVATE -fsanitize=thread -fno-omit-frame-pointer)
    target_link_options(${target} ${_link_scope} -fsanitize=thread)
  endif()
  if (GO_ENABLE_ASAN)
    target_compile_options(${target} PRIVATE -fsanitize=address -fno-omit-frame-pointer)
    target_link_options(${target} ${_link_scope} -fsanitize=address)
  endif()
  if (GO_ENABLE_UBSAN)
    target_compile_options(${target} PRIVATE -fsanitize=undefined)
    target_link_options(${target} ${_link_scope} -fsanitize=undefined)
  endif()
endfunction()

# Workspace-wide sanitizer flags: every library and executable configured below
# is compiled and linked with them. -fsanitize=* on the link line selects the
# compiler's own runtime; an explicit -ltsan/-lasan would add a second one (see
# apply_sanitizers).
#
# ThreadSanitizer applies in every build type (nostrc-85vxz). TSan models only
# the synchronization it compiled, and FindOrVendorNsync instruments the
# vendored nsync whenever it is on, so a build type that skipped these flags
# instrumented nothing else and could not even link a shared library that
# pulls those nsync objects (libnostr-json). AddressSanitizer and UBSan keep
# their Debug-only workspace flags.
if (GO_ENABLE_TSAN)
  if (CMAKE_BUILD_TYPE STREQUAL "Debug")
    add_compile_options(-fsanitize=thread -fno-omit-frame-pointer -O2)
  else()
    add_compile_options(-fsanitize=thread -fno-omit-frame-pointer)
  endif()
  add_link_options(-fsanitize=thread)
  set(CMAKE_EXE_LINKER_FLAGS_DEBUG "${CMAKE_EXE_LINKER_FLAGS_DEBUG} -fsanitize=thread")
  set(CMAKE_SHARED_LINKER_FLAGS_DEBUG "${CMAKE_SHARED_LINKER_FLAGS_DEBUG} -fsanitize=thread")
  set(CMAKE_MODULE_LINKER_FLAGS_DEBUG "${CMAKE_MODULE_LINKER_FLAGS_DEBUG} -fsanitize=thread")
  set(CMAKE_C_STANDARD_LIBRARIES "${CMAKE_C_STANDARD_LIBRARIES} -fsanitize=thread")
  # Also set for single-config generators
  set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} -fsanitize=thread")
  set(CMAKE_SHARED_LINKER_FLAGS "${CMAKE_SHARED_LINKER_FLAGS} -fsanitize=thread")
  set(CMAKE_MODULE_LINKER_FLAGS "${CMAKE_MODULE_LINKER_FLAGS} -fsanitize=thread")
elseif (CMAKE_BUILD_TYPE STREQUAL "Debug")
  if (GO_ENABLE_ASAN)
    add_compile_options(-fsanitize=address -fno-omit-frame-pointer -O2)
    add_link_options(-fsanitize=address)
    # Ensure compile/link driver always carries sanitizer in Debug (optimized)
    set(CMAKE_C_FLAGS_DEBUG "${CMAKE_C_FLAGS_DEBUG} -fsanitize=address -fno-omit-frame-pointer -O2")
    set(CMAKE_CXX_FLAGS_DEBUG "${CMAKE_CXX_FLAGS_DEBUG} -fsanitize=address -fno-omit-frame-pointer -O2")
    # Apply to all executables/shared libs as well (AppleClang needs it on the final link)
    set(CMAKE_EXE_LINKER_FLAGS_DEBUG "${CMAKE_EXE_LINKER_FLAGS_DEBUG} -fsanitize=address")
    set(CMAKE_SHARED_LINKER_FLAGS_DEBUG "${CMAKE_SHARED_LINKER_FLAGS_DEBUG} -fsanitize=address")
    set(CMAKE_MODULE_LINKER_FLAGS_DEBUG "${CMAKE_MODULE_LINKER_FLAGS_DEBUG} -fsanitize=address")
  endif()
  if (GO_ENABLE_UBSAN)
    add_compile_options(-fsanitize=undefined -O2)
    add_link_options(-fsanitize=undefined)
    set(CMAKE_C_FLAGS_DEBUG "${CMAKE_C_FLAGS_DEBUG} -fsanitize=undefined -O2")
    set(CMAKE_CXX_FLAGS_DEBUG "${CMAKE_CXX_FLAGS_DEBUG} -fsanitize=undefined -O2")
    set(CMAKE_EXE_LINKER_FLAGS_DEBUG "${CMAKE_EXE_LINKER_FLAGS_DEBUG} -fsanitize=undefined")
    set(CMAKE_SHARED_LINKER_FLAGS_DEBUG "${CMAKE_SHARED_LINKER_FLAGS_DEBUG} -fsanitize=undefined")
    set(CMAKE_MODULE_LINKER_FLAGS_DEBUG "${CMAKE_MODULE_LINKER_FLAGS_DEBUG} -fsanitize=undefined")
  endif()
  # Ensure executables and shared libs link the sanitizer runtime
  if (GO_ENABLE_ASAN)
    set(CMAKE_EXE_LINKER_FLAGS_DEBUG "${CMAKE_EXE_LINKER_FLAGS_DEBUG} -fsanitize=address")
    set(CMAKE_SHARED_LINKER_FLAGS_DEBUG "${CMAKE_SHARED_LINKER_FLAGS_DEBUG} -fsanitize=address")
    set(CMAKE_MODULE_LINKER_FLAGS_DEBUG "${CMAKE_MODULE_LINKER_FLAGS_DEBUG} -fsanitize=address")
    set(CMAKE_C_STANDARD_LIBRARIES "${CMAKE_C_STANDARD_LIBRARIES} -fsanitize=address")
    set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} -fsanitize=address")
    set(CMAKE_SHARED_LINKER_FLAGS "${CMAKE_SHARED_LINKER_FLAGS} -fsanitize=address")
    set(CMAKE_MODULE_LINKER_FLAGS "${CMAKE_MODULE_LINKER_FLAGS} -fsanitize=address")
  endif()
  if (GO_ENABLE_UBSAN)
    set(CMAKE_EXE_LINKER_FLAGS_DEBUG "${CMAKE_EXE_LINKER_FLAGS_DEBUG} -fsanitize=undefined")
    set(CMAKE_SHARED_LINKER_FLAGS_DEBUG "${CMAKE_SHARED_LINKER_FLAGS_DEBUG} -fsanitize=undefined")
    set(CMAKE_MODULE_LINKER_FLAGS_DEBUG "${CMAKE_MODULE_LINKER_FLAGS_DEBUG} -fsanitize=undefined")
    set(CMAKE_C_STANDARD_LIBRARIES "${CMAKE_C_STANDARD_LIBRARIES} -fsanitize=undefined")
    set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} -fsanitize=undefined")
    set(CMAKE_SHARED_LINKER_FLAGS "${CMAKE_SHARED_LINKER_FLAGS} -fsanitize=undefined")
    set(CMAKE_MODULE_LINKER_FLAGS "${CMAKE_MODULE_LINKER_FLAGS} -fsanitize=undefined")
  endif()
endif()

# Resolve this option before libjson tests inspect it on the first configure.
option(NOSTR_WITH_GLIB "Enable GLib integration layer in libnostr (fails if requested but unavailable)" ON)

# Layer 0 foundations precede Layer 1 libnostr.
add_subdirectory(libgo)
add_subdirectory(libjson)
add_subdirectory(libnostr)
apply_sanitizers(nostr)

# Applications inherit sanitizer setup and the foundations' usage requirements.
option(BUILD_RELAYD "Build the relayd application (requires nsync)" ON)
if (BUILD_RELAYD AND EXISTS ${CMAKE_SOURCE_DIR}/apps/relayd/CMakeLists.txt)
  add_subdirectory(apps/relayd)
endif()

# FIPS keeps pure protocol code separate from its runtime/I/O host.
option(BUILD_FIPS "Build the FIPS protocol core and host daemon skeletons" ON)
if(BUILD_FIPS)
  add_subdirectory(libfips-core)
  if(TARGET go_fiber)
    add_subdirectory(fipsd)
  else()
    message(STATUS "Skipping fipsd: the go_fiber runtime is unavailable on this platform")
  endif()
endif()

# Both backend layouts compile the same pinned vendor sources. Patch only build
# copies so configuring never dirties the submodule (nostrc-wktgk).
include(cmake/NostrdbPatches.cmake)
nostrc_patch_nostrdb(nostrdb)
nostrc_patch_nostrdb(nostrdb_vendored)
if(BUILD_TESTING AND UNIX AND (TARGET nostrdb OR TARGET nostrdb_vendored))
  add_executable(test_nostrdb_vendor_ub components/nostrdb/tests/test_vendor_ub.c)
  if(TARGET nostrdb)
    target_link_libraries(test_nostrdb_vendor_ub PRIVATE nostrdb)
  else()
    target_link_libraries(test_nostrdb_vendor_ub PRIVATE nostrdb_vendored)
  endif()
  add_test(NAME nostrdb_vendor_ub COMMAND test_nostrdb_vendor_ub)
  set_tests_properties(nostrdb_vendor_ub PROPERTIES TIMEOUT 30 LABELS "storage;nostrdb")
endif()
nostrc_link_json_core()

# libhanami option (subdirectory added after NipOptions so nip34 target is available)
option(BUILD_LIBHANAMI "Build libhanami (Blossom + libgit2 integration)" ON)

# Mock relay testing framework (optional, for unit tests). The directory is
# Testing/, capital T: a lowercase path only resolves on a case-insensitive
# file system, so Linux silently skipped it (nostrc-ig0z). No EXISTS guard:
# with the option on, a missing directory must fail configure, not drop
# nostr_testing and every test gated on TARGET nostr_testing.
option(BUILD_TESTING_FRAMEWORK "Build the mock relay testing framework" ${BUILD_TESTING})
if(BUILD_TESTING_FRAMEWORK)
  add_subdirectory(Testing)
endif()

# NIPs are added via NipOptions.cmake per-NIP toggles; avoid adding nips/ twice.
# Include NIP options/subdirs after global sanitizer flags so all NIP targets inherit them.
# Force-enable NIP-34 and NIP-11 when building libhanami (required dependencies)
if(BUILD_LIBHANAMI)
  set(ENABLE_NIP34 ON CACHE BOOL "Enable nip34 (required by libhanami)" FORCE)
  set(ENABLE_NIP11 ON CACHE BOOL "Enable nip11 (required by libhanami)" FORCE)
endif()
# Declare before dependency resolution on a fresh configure.
option(BUILD_GROUNDHOG "Build the Groundhog messaging app shell" OFF)
if(BUILD_GROUNDHOG AND (NOT WITH_NOSTRDB OR NOT LIBNOSTR_WITH_NOSTRDB))
  message(FATAL_ERROR
    "Groundhog qualification requires WITH_NOSTRDB=ON and LIBNOSTR_WITH_NOSTRDB=ON; "
    "nostrdb-disabled core builds are not Groundhog gates (see docs/TESTING.md).")
endif()
if(BUILD_GROUNDHOG)
  set(ENABLE_NIP02 ON CACHE BOOL "Enable nip02 (required by Groundhog)" FORCE)
endif()
# Groundhog's NIP-29 groups (qp24.12.2) need nips/nip29: register it here like
# any NIP so it is added once, with the global flags, instead of by Groundhog.
if(BUILD_GROUNDHOG)
  set(ENABLE_NIP29 ON CACHE BOOL "Enable nip29 (required by Groundhog)" FORCE)
endif()

# nips/nip5f and nostr-gtk register app-coupled tests before apps/ is added, so
# this option must already have its default value on a fresh configure.
option(BUILD_APPS "Build application binaries under apps/" ON)

include(${CMAKE_SOURCE_DIR}/NipOptions.cmake)

option(ENABLE_BUD02 "Build BUD-02 Blossom authorization codec" ON)
if(ENABLE_BUD02)
  add_subdirectory(nips/bud02)
endif()

# GObject wrapper option is declared early so the testkit guard below can see it.
option(BUILD_NOSTR_GOBJECT "Build nostr-gobject GObject wrapper" ON)
# Groundhog and nostr_gtk_portable must use one runtime GObject type registry.
# Keep the ordinary static/shared policy for builds without Groundhog.
set(NOSTR_GOBJECT_BUILD_SHARED ${BUILD_GROUNDHOG})

# One libnostr per process (nostrc-0y5t6). libnostr, libgo, the NIP libraries,
# nostrdb_storage and vendored nsync are static archives, and every executable
# links them. A shared library in the same process that copied them in
# (shared nostr_gobject did, ~950 symbols) would carry a second set of their
# globals -- two named-mutex pools, two init refcounts, two libgo schedulers;
# ASan aborts with "odr-violation" on nostr_named_mutex_pool. On ELF such a
# shared library links the archives only for its executable consumers: its own
# references stay undefined, GNU ld pulls the archive members it needs into the
# executable and exports them, and the library binds to that one copy at load
# time (as libnostr-json does, libjson/CMakeLists.txt). Apple's ld64 does not
# pull archive members for a dylib's references, and a DLL may not have
# undefined references, so macOS and Windows keep the embedded copies.
if(NOSTR_GOBJECT_BUILD_SHARED AND NOT APPLE AND NOT WIN32)
  set(NOSTRC_ARCHIVES_FROM_EXECUTABLE ON)
else()
  set(NOSTRC_ARCHIVES_FROM_EXECUTABLE OFF)
endif()

# nostrc_link_archives(<target> <PUBLIC|PRIVATE|INTERFACE> <dep>...)
# Link in-tree static archives (or targets that bring them) to <target>; with
# NOSTRC_ARCHIVES_FROM_EXECUTABLE, a shared <target> gets only their compile
# usage requirements, and the link items reach the link of every consumer that
# is not itself marked NOSTRC_ARCHIVES_FROM_EXECUTABLE (the condition is
# evaluated on the target being linked).
function(nostrc_link_archives target scope)
  # A shared consumer of a static GObject layer also needs this policy even
  # when Groundhog is disabled: hidden archive copies cannot share GTypes or
  # supply libnostr-json's executable-owned core symbols.
  get_target_property(_nla_local ${target} NOSTRC_ARCHIVES_FROM_EXECUTABLE)
  if(NOT NOSTRC_ARCHIVES_FROM_EXECUTABLE AND NOT _nla_local)
    target_link_libraries(${target} ${scope} ${ARGN})
    return()
  endif()
  get_target_property(_nla_type ${target} TYPE)
  if(_nla_type STREQUAL "SHARED_LIBRARY")
    set_property(TARGET ${target} PROPERTY NOSTRC_ARCHIVES_FROM_EXECUTABLE ON)
    # GNU ld extracts archive members for a shared library's undefined
    # references only if that library is needed by the link; under the
    # --as-needed default of Debian/Ubuntu toolchains, an executable that
    # reaches it only through another shared library would leave them
    # unresolved.
    target_link_options(${target} INTERFACE
      "$<$<NOT:$<BOOL:$<TARGET_PROPERTY:NOSTRC_ARCHIVES_FROM_EXECUTABLE>>>:LINKER:--no-as-needed>")
  endif()
  foreach(_nla_dep IN LISTS ARGN)
    target_link_libraries(${target} ${scope}
      "$<$<NOT:$<BOOL:$<TARGET_PROPERTY:NOSTRC_ARCHIVES_FROM_EXECUTABLE>>>:${_nla_dep}>")
    if(TARGET ${_nla_dep})
      target_include_directories(${target} ${scope}
        "$<TARGET_PROPERTY:${_nla_dep},INTERFACE_INCLUDE_DIRECTORIES>")
      target_compile_definitions(${target} ${scope}
        "$<TARGET_PROPERTY:${_nla_dep},INTERFACE_COMPILE_DEFINITIONS>")
    endif()
  endforeach()
endfunction()

# Shared test infrastructure (testkit) — must come before libraries that use it.
# The testkit hard-depends on nostr-gobject headers (storage_ndb.h), so skip it
# in builds that disable the GObject wrapper (e.g. libhanami-focused CI).
if(BUILD_TESTING AND BUILD_NOSTR_GOBJECT)
  add_subdirectory(tests/testkit)
endif()

# Marmot protocol library (MLS + Nostr) — depends on OpenSSL + libsodium
option(BUILD_LIBMARMOT "Build libmarmot (Marmot protocol library)" ON)
if (BUILD_LIBMARMOT)
  add_subdirectory(libmarmot)
endif()

# Layer 3 transport, Layer 4 portable codecs, then Layer 5 vault/Git policy.
set(_blossom_default OFF)
if(ENABLE_BUD02)
  set(_blossom_default ON)
endif()
option(BUILD_LIBBLOSSOM "Build libblossom HTTP transport" ${_blossom_default})
unset(_blossom_default)
if(BUILD_LIBBLOSSOM)
  add_subdirectory(libblossom)
endif()
set(_porthome_default OFF)
if(BUILD_LIBBLOSSOM AND ENABLE_NIP44)
  set(_porthome_default ON)
endif()
option(BUILD_LIBPORTHOME "Build libporthome portable sealed-object codecs" ${_porthome_default})
unset(_porthome_default)
if(BUILD_LIBPORTHOME)
  add_subdirectory(libporthome)
endif()
set(_vault_default OFF)
if(BUILD_LIBPORTHOME AND BUILD_LIBBLOSSOM AND ENABLE_NIP44 AND ENABLE_NIP59)
  set(_vault_default ON)
endif()
option(BUILD_LIBVAULT "Build libvault shared-vault policy and codecs" ${_vault_default})
unset(_vault_default)
if(BUILD_LIBVAULT)
  add_subdirectory(libvault)
endif()
set(_vault_marmot_default OFF)
if(BUILD_LIBVAULT AND BUILD_LIBMARMOT)
  set(_vault_marmot_default ON)
endif()
option(BUILD_LIBVAULT_MARMOT "Build libvault-marmot MLS grant carrier" ${_vault_marmot_default})
unset(_vault_marmot_default)
if(BUILD_LIBVAULT_MARMOT)
  add_subdirectory(libvault-marmot)
endif()
if(BUILD_LIBHANAMI)
  add_subdirectory(libhanami)
endif()

# Layer 6 GObject wrappers follow all their lower-layer dependencies.
# Marmot GObject wrapper (requires libmarmot + GLib/GObject/GIO)
option(BUILD_MARMOT_GOBJECT "Build marmot-gobject GObject wrapper (requires libmarmot + GLib)" ON)
if (BUILD_MARMOT_GOBJECT AND BUILD_LIBMARMOT)
  add_subdirectory(marmot-gobject)
endif()

# GObject wrapper layer (nostr-gobject-1.0) — must come after NIP targets
# (option declared above, before the testkit guard)
if (BUILD_NOSTR_GOBJECT)
  add_subdirectory(nostr-gobject)
endif()

# GTK4/libadwaita widget library (nostr-gtk-1.0) — depends on nostr-gobject
option(BUILD_NOSTR_GTK "Build nostr-gtk widget library (requires GTK4 + libadwaita)" ON)
# nostr_gtk_portable is a shared library, so its link must resolve the nostrdb
# symbols that content_renderer.c and nostr_gobject's storage_ndb.c reference;
# they come only from nostrdb_storage. Static nostr_gobject consumers without
# nostrdb (the Windows signer build, WITH_NOSTRDB=OFF) never pull those
# objects, but a DLL/dylib/ELF library built from them cannot link.
if (BUILD_NOSTR_GTK AND NOT TARGET nostrdb_storage)
  message(STATUS "nostr-gtk: not built; it needs the nostrdb storage component (WITH_NOSTRDB=ON)")
elseif (BUILD_NOSTR_GTK)
  add_subdirectory(nostr-gtk)
endif()

# Add the shared test tree after its library dependencies.
if(BUILD_TESTING)
  add_subdirectory(tests)
endif()

# Layer 7 services and applications follow the libraries.
if (SIGNET_ENABLE AND EXISTS ${CMAKE_SOURCE_DIR}/signet/CMakeLists.txt)
  add_subdirectory(signet)
endif()

# GNostr apps (GTK4/GLib/libsecret) — make building apps optional for CI jobs that only need libraries
if (BUILD_APPS)
  add_subdirectory(apps)
endif()

# Testing and debugging tools
add_subdirectory(tools)

# Performance and memory benchmarks (optional, for nightly CI)
if(EXISTS ${CMAKE_SOURCE_DIR}/benchmark/CMakeLists.txt)
  add_subdirectory(benchmark)
endif()

# Examples
add_executable(relay_smoke examples/relay_smoke.c)
target_link_libraries(relay_smoke PRIVATE libnostr nostr_json)
# nsync resolved once at the top of this file; nostrc::nsync (INTERFACE)
# carries include dirs + link line for both system and vendored modes.
target_link_libraries(relay_smoke PRIVATE nostrc::nsync)
apply_sanitizers(relay_smoke)

# NostrdB store demo (optional; requires an installed 'nostrdb' library)
option(ENABLE_NOSTRDB_DEMO "Build ndb_store_demo (requires nostrdb library)" OFF)
if (ENABLE_NOSTRDB_DEMO)
  find_library(NOSTRDB_LIB nostrdb)
  if (NOSTRDB_LIB)
    add_executable(ndb_store_demo examples/ndb_store_demo.c)
    target_link_libraries(ndb_store_demo PRIVATE libnostr nostr_json ${NOSTRDB_LIB})
    target_include_directories(ndb_store_demo PRIVATE ${NSYNC_INCLUDE_DIR})
    target_link_libraries(ndb_store_demo PRIVATE ${NSYNC_LIB})
    apply_sanitizers(ndb_store_demo)
  else()
    message(WARNING "nostrdb library not found; skipping ndb_store_demo. Set ENABLE_NOSTRDB_DEMO=ON and provide NOSTRDB_LIB path to build.")
  endif()
endif()


# GNOME consumers are registered last, including nostr-homed's optional
# syncd/FUSE assembly. Its base PAM/authd targets never link that assembly.
if (ENABLE_NOSTR_HOMED)
  add_subdirectory(gnome/nostr-homed)
endif()

if (BUILD_GROUNDHOG)
  add_subdirectory(gnome/groundhog)
else()
  message(STATUS "Skipping Groundhog (BUILD_GROUNDHOG=OFF); enable it with -DBUILD_GROUNDHOG=ON and libqrencode installed")
endif()

# --- GNOME integration (Seahorse helpers, optional PKCS#11) ---
# Provide toggles so non-GNOME environments/builders aren't broken by missing deps.
# Note: the former GNOSTR_ENABLE_GOA option and its `gnome/goa/` subtree were
# removed (see bead nostrc-hock). The out-of-tree GoaProvider subclass could
# never be loaded by goa-daemon, whose providers are statically registered via
# ensure_builtins_loaded() in src/goabackend/goaprovider.c. GNOME desktop
# integration will instead use the stock WebDAV provider (GNOME 3.46+) with a
# localhost DAV bridge -- see the parent epic for details.
option(GNOSTR_ENABLE_SEAHORSE_HELPERS "Build Seahorse/Secret Service helpers" OFF)
option(GNOSTR_WITH_PKCS11 "Build p11-kit module" OFF)
option(ENABLE_NOSTR_DAV "Build localhost CalDAV/CardDAV/WebDAV bridge daemon" OFF)
option(ENABLE_NOSTR_DISPATCHER "Build nostr-dispatcher (nostr: link kind router, org.nostr.Dispatcher1)" OFF)
option(ENABLE_NOSTR_SEAL "Build nostr-seal (encrypt files for npubs / a passphrase)" OFF)
option(ENABLE_NOSTR_SEARCH_PROVIDER "Build nostr-search-provider (GNOME Shell search over the session relay)" OFF)
option(ENABLE_NOSTR_WALLET_AGENT "Build nostr-wallet-agent (org.nostr.Wallet1 NWC session service)" OFF)

if (GNOSTR_ENABLE_SEAHORSE_HELPERS OR GNOSTR_WITH_PKCS11)
  find_package(PkgConfig REQUIRED)
endif()

if (GNOSTR_ENABLE_SEAHORSE_HELPERS)
  pkg_check_modules(GLIB REQUIRED IMPORTED_TARGET glib-2.0 gobject-2.0 gio-2.0)
  pkg_check_modules(LIBSECRET REQUIRED IMPORTED_TARGET libsecret-1)
  if (NOT TARGET gnostr-secret)  # nips/nip55l may have added it already
    add_subdirectory(gnome/seahorse)
  endif()
endif()

if (GNOSTR_WITH_PKCS11)
  find_package(PkgConfig REQUIRED)
  pkg_check_modules(P11KIT REQUIRED IMPORTED_TARGET p11-kit-1)
  add_subdirectory(pkcs11)
endif()

option(ENABLE_LIBNOSTR_PUBLISH "Build libnostr-publish (shared relay publish core; implied by ENABLE_NOSTR_DAV)" OFF)
option(ENABLE_NOSTR_SHARE "Build nostr-share (Share to Nostr CLI + dialog; needs BUILD_LIBHANAMI)" OFF)
if ((ENABLE_LIBNOSTR_PUBLISH OR ENABLE_NOSTR_DAV OR ENABLE_NOSTR_SHARE OR ENABLE_NOSTR_WALLET_AGENT) AND NOT TARGET nostr-publish)
  add_subdirectory(gnome/libnostr-publish)
endif()

if (ENABLE_NOSTR_DAV)
  add_subdirectory(gnome/nostr-dav)
endif()

if (ENABLE_NOSTR_DISPATCHER)
  add_subdirectory(gnome/nostr-dispatcher)
endif()

if (ENABLE_NOSTR_SEAL)
  add_subdirectory(gnome/nostr-seal)
endif()

if (ENABLE_NOSTR_SHARE)
  add_subdirectory(gnome/nostr-share)
endif()

if (ENABLE_NOSTR_SEARCH_PROVIDER)
  add_subdirectory(gnome/nostr-search-provider)
endif()
# NIP-07 browser bridge host (nostrc-jjyp). apps/grotto adds the same
# directory for dev builds; this path serves BUILD_APPS=OFF packaging.
option(ENABLE_NOSTR_SIGNER_WEBEXT_HOST "Build nostr-signer-webext-host (NIP-07 native-messaging host -> org.nostr.Signer)" OFF)
if (ENABLE_NOSTR_SIGNER_WEBEXT_HOST AND NOT TARGET nostr-signer-webext-host)
  add_subdirectory(apps/grotto/native-host)
endif()

if (ENABLE_NOSTR_WALLET_AGENT)
  add_subdirectory(gnome/nostr-wallet-agent)
endif()

# nostr-nautilus (nostrc-xlf3): GNOME Files context menu → nostr-share /
# nostr-seal. Defaults ON only when libnautilus-extension-4 is installed.
set(_nostr_nautilus_default OFF)
find_package(PkgConfig QUIET)
if (PKG_CONFIG_FOUND)
  pkg_check_modules(_NOSTR_NAUTILUS_PROBE QUIET libnautilus-extension-4>=43)
  if (_NOSTR_NAUTILUS_PROBE_FOUND)
    set(_nostr_nautilus_default ON)
  endif()
endif()
option(ENABLE_NOSTR_NAUTILUS "Build the nostr-nautilus Files extension" ${_nostr_nautilus_default})
if (ENABLE_NOSTR_NAUTILUS)
  add_subdirectory(gnome/nostr-nautilus)
endif()

# org.nostr.Settings preferences app (nostrc-janr). Self-contained block.
option(ENABLE_NOSTR_SETTINGS "Build nostr-settings (org.nostr.Settings preferences app)" OFF)
if (ENABLE_NOSTR_SETTINGS)
  if (NOT TARGET nostr-publish)
    add_subdirectory(gnome/libnostr-publish)
  endif()
  if (NOT TARGET gnostr-secret)
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(NOSTR_SETTINGS_LIBSECRET QUIET libsecret-1)
    if (NOSTR_SETTINGS_LIBSECRET_FOUND)
      add_subdirectory(gnome/seahorse)
    endif()
  endif()
  add_subdirectory(gnome/nostr-settings)
endif()

# GNOME Shell extension "Nostr" (nostrc-33f1): Quick Settings relay toggle,
# relay stats, wallet balance. Self-contained block; installs data only.
option(ENABLE_NOSTR_SHELL_EXTENSION "Install the Nostr GNOME Shell extension (nostr@nostr.org)" OFF)
if (ENABLE_NOSTR_SHELL_EXTENSION)
  add_subdirectory(gnome/nostr-shell-extension)
endif()

## GLib demo: only if libnostr built with GLib support
if (TARGET nostr)
  get_target_property(_nostr_defs nostr COMPILE_DEFINITIONS)
  if (NOSTR_WITH_GLIB)
    # Try to reuse GLib pkg from libnostr configuration
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(GLIB QUIET IMPORTED_TARGET glib-2.0>=2.50 gobject-2.0>=2.50)
    if (GLIB_FOUND)
      add_executable(json_provider_demo examples/json_provider_demo.c)
      target_link_libraries(json_provider_demo PRIVATE libnostr nostr_json PkgConfig::GLIB)
      target_compile_definitions(json_provider_demo PRIVATE NOSTR_ENABLE_LEGACY_ALIASES=0)
      target_include_directories(json_provider_demo PRIVATE 
        libnostr/include 
        ${CMAKE_BINARY_DIR}/libnostr/generated)
      # nsync dependency required via libgo headers used transitively;
      # nostrc::nsync is resolved centrally (system or vendored copy).
      target_link_libraries(json_provider_demo PRIVATE nostrc::nsync)
      apply_sanitizers(json_provider_demo)
    endif()
  endif()
endif()


# Optional GObject Introspection generation
option(NOSTR_ENABLE_GI "Enable GIR/typelib generation target" OFF)
if (NOSTR_ENABLE_GI)
  find_package(PkgConfig REQUIRED)
  # Ensure our pkg-config files are available at build time by adding build-time pc dirs if needed
  # Consumers typically run this after an install, but for convenience we'll use build artifacts too.
  find_program(G_IR_SCANNER g-ir-scanner)
  find_program(G_IR_COMPILER g-ir-compiler)
  if (G_IR_SCANNER AND G_IR_COMPILER)
    # Includes needed for headers referenced by libnostr public headers.
    # NSYNC_INCLUDE_DIR is set by cmake/FindOrVendorNsync.cmake (system or vendored).
    set(NOSTR_GI_LIBGO_INCLUDE_DIRS
      ${CMAKE_SOURCE_DIR}/libgo/include
      ${CMAKE_SOURCE_DIR}/libgo/include/go
    )

    # Create temporary shared wrappers around static libs for GIR to link
    # without changing how main targets are built.
    set(GIR_WRAPPER_DIR "${CMAKE_BINARY_DIR}/gir_wrappers")
    file(MAKE_DIRECTORY ${GIR_WRAPPER_DIR})
    set(GIR_DUMMY_SRC "${GIR_WRAPPER_DIR}/dummy.c")
    file(WRITE ${GIR_DUMMY_SRC} "/* GIR shared wrapper */\nint _nostr_gir_dummy(void){return 0;}\n")

    get_target_property(_nostr_gir_type nostr TYPE)
    if(_nostr_gir_type STREQUAL "STATIC_LIBRARY")
      add_library(nostr_shared SHARED ${GIR_DUMMY_SRC})
      target_link_libraries(nostr_shared PRIVATE nostr)
      if(APPLE)
        target_link_options(nostr_shared PRIVATE "-Wl,-force_load,$<TARGET_FILE:nostr>")
      else()
        target_link_options(nostr_shared PRIVATE -Wl,--whole-archive $<TARGET_FILE:nostr> -Wl,--no-whole-archive)
      endif()
      set(_nostr_gir_target nostr_shared)
      set(_nostr_gir_library nostr_shared)
    else()
      # Link the real DSO: --whole-archive cannot copy a shared library's API
      # into an otherwise empty wrapper (and --as-needed can discard it).
      set(_nostr_gir_target nostr)
      set(_nostr_gir_library nostr)
    endif()
    # libjson is always shared; it never needs an archive wrapper.
    add_custom_command(
      OUTPUT ${CMAKE_BINARY_DIR}/gir/Nostr-1.0.typelib
      COMMAND ${CMAKE_COMMAND} -E make_directory ${CMAKE_BINARY_DIR}/gir
      # Ensure scanner can resolve libraries at runtime
      COMMAND ${CMAKE_COMMAND} -E env
        GI_SCANNER_DISABLE_CACHE=1
        DYLD_FALLBACK_LIBRARY_PATH=$<TARGET_FILE_DIR:${_nostr_gir_target}>:$<TARGET_FILE_DIR:nostr_json>:${CMAKE_BINARY_DIR}/libnostr:${CMAKE_BINARY_DIR}/libjson:$ENV{DYLD_FALLBACK_LIBRARY_PATH}
        LD_LIBRARY_PATH=$<TARGET_FILE_DIR:${_nostr_gir_target}>:$<TARGET_FILE_DIR:nostr_json>:${CMAKE_BINARY_DIR}/libnostr:${CMAKE_BINARY_DIR}/libjson:$ENV{LD_LIBRARY_PATH}
        ${G_IR_SCANNER}
        --cflags-begin -std=gnu11 -xc -DNOSTR_WITH_GLIB=1 --cflags-end
        --namespace=Nostr
        --nsversion=1.0
        --symbol-prefix=nostr_
        --identifier-prefix=Nostr
        --warn-all
        --library ${_nostr_gir_library}
        --extra-library nostr-json
        --library-path $<TARGET_FILE_DIR:${_nostr_gir_target}>
        --library-path $<TARGET_FILE_DIR:nostr_json>
        --library-path ${CMAKE_BINARY_DIR}/libnostr
        --library-path ${CMAKE_BINARY_DIR}/libjson
        --pkg glib-2.0 --pkg gobject-2.0
        --pkg jansson --pkg libwebsockets --pkg openssl --pkg libsecp256k1
        -I ${CMAKE_SOURCE_DIR}/libnostr/include
        -I ${CMAKE_SOURCE_DIR}/libgo/include
        -I ${CMAKE_SOURCE_DIR}/libgo/include/go
        $<$<BOOL:${NSYNC_INCLUDE_DIR}>:-I${NSYNC_INCLUDE_DIR}>
        -I ${CMAKE_BINARY_DIR}/libnostr/generated
        -I ${CMAKE_BINARY_DIR}/libnostr/include
        -I ${CMAKE_BINARY_DIR}/libjson/include
        -I ${CMAKE_BINARY_DIR}/libgo/include
        ${CMAKE_SOURCE_DIR}/libnostr/include/nostr-utils.h
        ${CMAKE_SOURCE_DIR}/libnostr/include/nostr-event.h
        ${CMAKE_SOURCE_DIR}/libnostr/include/nostr-filter.h
        --output ${CMAKE_BINARY_DIR}/gir/Nostr-1.0.gir
      COMMAND ${G_IR_COMPILER} ${CMAKE_BINARY_DIR}/gir/Nostr-1.0.gir -o ${CMAKE_BINARY_DIR}/gir/Nostr-1.0.typelib
      DEPENDS nostr nostr_json
      VERBATIM
    )
    # Provide a buildable target that depends on the generated typelib
    add_custom_target(nostr-gir ALL
      DEPENDS ${CMAKE_BINARY_DIR}/gir/Nostr-1.0.typelib
    )
  endif()
endif()

if(APPLE)
    add_definitions(-D_DARWIN_C_SOURCE)
else()
    add_definitions(-D_POSIX_C_SOURCE=200809L)
endif()


# nostrc-xw95: keep assert() live in every test executable.
# The tree builds Release, which defines NDEBUG, and under NDEBUG
# `assert(expr)` expands to ((void)0): a test written as
# `int r = f(); assert(r == 0);` then checks nothing and leaves `r` unused,
# which is also why a freestanding -Werror + BUILD_TESTING build failed with
# dozens of unused-variable errors. signet/tests already does this per
# directory (fp-3126); this applies the same rule tree-wide to executables
# built from a tests/ source, without touching shipped targets. -UNDEBUG is
# appended after CMAKE_C_FLAGS_RELEASE's -DNDEBUG on the command line, so it
# wins.
function(nostrc_keep_test_asserts dir)
  get_property(_targets DIRECTORY "${dir}" PROPERTY BUILDSYSTEM_TARGETS)
  foreach(_t IN LISTS _targets)
    get_target_property(_type ${_t} TYPE)
    if(NOT _type STREQUAL "EXECUTABLE")
      continue()
    endif()
    get_target_property(_srcs ${_t} SOURCES)
    get_target_property(_sdir ${_t} SOURCE_DIR)
    foreach(_s IN LISTS _srcs)
      if(_s MATCHES "^\\$<")
        continue()
      endif()
      if(NOT IS_ABSOLUTE "${_s}")
        set(_s "${_sdir}/${_s}")
      endif()
      if(_s MATCHES "/tests/")
        set_property(TARGET ${_t} APPEND PROPERTY COMPILE_OPTIONS -UNDEBUG)
        break()
      endif()
    endforeach()
  endforeach()
  get_property(_subdirs DIRECTORY "${dir}" PROPERTY SUBDIRECTORIES)
  foreach(_d IN LISTS _subdirs)
    nostrc_keep_test_asserts("${_d}")
  endforeach()
endfunction()
# Not gated on BUILD_TESTING: several subtrees (libgo fiber, nips/*) build
# their test executables regardless, and those must not compile to no-ops.
if(NOT MSVC)
  nostrc_keep_test_asserts("${CMAKE_SOURCE_DIR}")
endif()

nostrc_finalize_test_inventory()
