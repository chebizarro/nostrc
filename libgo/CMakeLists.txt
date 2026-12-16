# Option to enable verbose fiber scheduler debug logging
option(GOF_DEBUG "Enable debug logging in libgo_fiber scheduler" OFF)
# Language standard and warnings
set(CMAKE_C_STANDARD 11)

set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

option(GO_WARNINGS_AS_ERRORS "Treat warnings as errors" OFF)

function(apply_warnings target)
  target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic)
  if(GO_WARNINGS_AS_ERRORS)
    target_compile_options(${target} PRIVATE -Werror)
  endif()
endfunction()

cmake_minimum_required(VERSION 3.22)
# Concurrency primitives inspired by Go: channels, contexts, wait groups, etc.
project(libgo C)
include("${CMAKE_CURRENT_LIST_DIR}/../cmake/NostrcSanitizers.cmake")
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
  include("${CMAKE_CURRENT_LIST_DIR}/../cmake/NostrcTestInventory.cmake")
endif()
enable_language(ASM)

if(NOT COMMAND declare_component_version)
  include("${CMAKE_CURRENT_LIST_DIR}/../cmake/VersionHelpers.cmake")
endif()
option(ENABLE_COMPONENT_VERSIONING "Enable generated component version headers" ON)
declare_component_version(LIBGO 0 3 1)

# Optional: enable more aggressive local optimizations for libgo
include(CheckCCompilerFlag)
include(CheckIPOSupported)
option(GO_OPTIMIZE_NATIVE "Build libgo with -O3 -march=native and related perf flags" OFF)
option(GO_ENABLE_LTO "Enable Link-Time Optimization for libgo" OFF)
function(apply_libgo_optimizations target)
  if(GO_OPTIMIZE_NATIVE)
    # Compile-time optimization level (does not override user's global, only augments target)
    check_c_compiler_flag("-O3" HAS_O3)
    if(HAS_O3)
      target_compile_options(${target} PRIVATE -O3)
    endif()
    # CPU tuning to local machine
    check_c_compiler_flag("-march=native" HAS_MARCH_NATIVE)
    if(HAS_MARCH_NATIVE)
      target_compile_options(${target} PRIVATE -march=native)
    endif()
    # Avoid interposition overheads inside this TU
    check_c_compiler_flag("-fno-semantic-interposition" HAS_FNO_SEM_INT)
    if(HAS_FNO_SEM_INT)
      target_compile_options(${target} PRIVATE -fno-semantic-interposition)
    endif()
  endif()
endfunction()

# Include the header files
include_directories(include)
# Also include libnostr public headers for metrics integration
# Use path relative to this CMakeLists.txt so it works standalone and as a subdir
include_directories(${CMAKE_CURRENT_LIST_DIR}/../libnostr/include)

# Allow tuning of channel prefetch distance at compile time.
# Default matches channel.c internal default when not defined.
set(NOSTR_PREFETCH_DISTANCE "1" CACHE STRING "Prefetch distance (in slots) for libgo channels")

# Allow configuration of cacheline size for padding/alignment.
set(NOSTR_CACHELINE "64" CACHE STRING "Assumed cacheline size for padding/alignment in libgo (bytes)")

set(LIBGO_SOURCES
  src/go.c
  src/context.c
  src/channel.c
  src/wait_group.c
  src/hash_map.c
  src/counter.c
  src/select.c
  src/string_array.c
  src/int_array.c
  src/ticker.c
  src/error.c
  src/metrics_stub.c
  src/fiber_hooks_stub.c
  src/blocking_executor.c
)

# Enable CTest for module-specific tests
enable_testing()

# Build library exposing public headers from `include/`.
#
# B2 / D-3 (packaging plan): the installed artifact is renamed to `libnostrgo`
# so it no longer collides with gccgo's Debian `libgo` package and no longer
# emits the `liblibgo.a` double-prefix. In-tree CMake consumers may reference
# either the new canonical target `nostrgo` or the compatibility ALIAS `libgo`
# (kept for one release to avoid touching ~250 consumer references at once).
add_library(nostrgo ${LIBGO_SOURCES})
add_library(libgo ALIAS nostrgo)
include("${CMAKE_CURRENT_LIST_DIR}/../cmake/NostrcVisibility.cmake")
nostrc_library_visibility(nostrgo LIBGO_API libgo-export.h "${CMAKE_INSTALL_INCLUDEDIR}")
# libgo supplies weak metric hooks without depending on the upper-layer DLL.
target_compile_definitions(nostrgo PRIVATE NOSTR_METRICS_API=LIBGO_API)

set(LIBGO_PUBLIC_VERSION_HEADER
  "${CMAKE_CURRENT_BINARY_DIR}/generated/libgo/libgo-version.h")
file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/generated/libgo")
configure_file(
  "${CMAKE_CURRENT_SOURCE_DIR}/include/libgo/libgo-version.h.in"
  "${LIBGO_PUBLIC_VERSION_HEADER}"
  @ONLY)

# The component declaration uses the public LIBGO_ prefix while the target is
# `nostrgo`. Bridge VERSION + SOVERSION explicitly so apply_versioning() can
# stamp a real SONAME on shared builds (B1).
set(nostrgo_VERSION   "${LIBGO_VERSION}")
set(nostrgo_SOVERSION "${LIBGO_VERSION_MAJOR}")
set_target_properties(nostrgo PROPERTIES
  COMPONENT_VERSION_HEADER "${LIBGO_PUBLIC_VERSION_HEADER}"
  COMPONENT_VERSION_HEADER_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated"
  COMPONENT_VERSION_HEADER_INSTALL_DIR
    "${CMAKE_INSTALL_INCLUDEDIR}/libgo")
apply_versioning(nostrgo)

target_include_directories(nostrgo PUBLIC include ${CMAKE_CURRENT_LIST_DIR}/../libnostr/include)
target_compile_definitions(nostrgo PUBLIC NOSTR_PREFETCH_DISTANCE=${NOSTR_PREFETCH_DISTANCE})
target_compile_definitions(nostrgo PUBLIC NOSTR_CACHELINE=${NOSTR_CACHELINE})

# Allow A/B testing of refined signaling vs broadcast.
option(GO_CHANNEL_REFINED_SIGNALING "Use single-wakeup signaling in channels (signal on 0->1 and full->not-full)" ON)
if(GO_CHANNEL_REFINED_SIGNALING)
  target_compile_definitions(nostrgo PUBLIC NOSTR_REFINED_SIGNALING=1)
else()
  target_compile_definitions(nostrgo PUBLIC NOSTR_REFINED_SIGNALING=0)
endif()

# Optionally derive channel occupancy from indices to avoid hot size updates
option(GO_CHANNEL_DERIVE_SIZE "Compute channel occupancy from indices instead of maintaining size" OFF)
# GO_CHANNEL_ATOMIC_TRY only affects the single-lock ring (GO_CHANNEL_MPMC_SLOTS=OFF):
# with MPMC slots every try path is lock-free and follows the slot protocol, and
# the option is ignored (nostrc-75rv review F7).
option(GO_CHANNEL_ATOMIC_TRY "Lockless full/empty pre-check in try paths (single-lock ring only; ignored with GO_CHANNEL_MPMC_SLOTS=ON)" ON)
option(GO_CHANNEL_MPMC_SLOTS "Enable MPMC lock-free per-slot sequence protocol for channels" ON)
# By default a TSAN build falls back to the single-lock ring, so it never
# exercises the MPMC slot protocol that every other build ships.  Turn this on
# to keep the slots under TSAN (CI's tsan_mpmc cell; nostrc-75rv review F8).
option(GO_TSAN_MPMC_SLOTS "Keep the MPMC slot protocol in GO_ENABLE_TSAN builds" OFF)

# Under ThreadSanitizer, prefer fully locked try paths and disable MPMC slot protocol
if (GO_ENABLE_TSAN AND NOT GO_TSAN_MPMC_SLOTS)
  # Avoid non-atomic shared size field under TSAN by deriving occupancy from indices
  set(GO_CHANNEL_DERIVE_SIZE ON CACHE BOOL "Compute channel occupancy from indices instead of maintaining size" FORCE)
  set(GO_CHANNEL_ATOMIC_TRY OFF CACHE BOOL "Use atomic lockless full/empty check in try paths" FORCE)
  set(GO_CHANNEL_MPMC_SLOTS OFF CACHE BOOL "Enable MPMC lock-free per-slot sequence protocol for channels" FORCE)
elseif (GO_ENABLE_TSAN AND GO_TSAN_MPMC_SLOTS)
  # Undo a FORCE left in the cache by an earlier TSAN configure without the option.
  set(GO_CHANNEL_MPMC_SLOTS ON CACHE BOOL "Enable MPMC lock-free per-slot sequence protocol for channels" FORCE)
endif()
if(GO_CHANNEL_DERIVE_SIZE)
  target_compile_definitions(nostrgo PRIVATE NOSTR_CHANNEL_DERIVE_SIZE=1)
endif()
if(GO_CHANNEL_ATOMIC_TRY)
  target_compile_definitions(nostrgo PRIVATE NOSTR_CHANNEL_ATOMIC_TRY=1)
else()
  target_compile_definitions(nostrgo PRIVATE NOSTR_CHANNEL_ATOMIC_TRY=0)
endif()
if(GO_CHANNEL_MPMC_SLOTS)
  target_compile_definitions(nostrgo PRIVATE NOSTR_CHANNEL_MPMC_SLOTS=1)
else()
  target_compile_definitions(nostrgo PRIVATE NOSTR_CHANNEL_MPMC_SLOTS=0)
endif()

# No additional link requirements for the core library here.

# Optionally disable metrics in hot paths for maximum throughput
option(GO_CHANNEL_DISABLE_METRICS "Compile out channel hot-path metrics" OFF)
if(GO_CHANNEL_DISABLE_METRICS)
  target_compile_definitions(nostrgo PRIVATE NOSTR_CHANNEL_DISABLE_METRICS=1)
endif()

# Optionally enforce power-of-two capacity (round up) for faster masking
option(GO_CHANNEL_ENFORCE_POW2_CAP "Round capacity up to next power of two for channels" OFF)
if(GO_CHANNEL_ENFORCE_POW2_CAP)
  target_compile_definitions(nostrgo PRIVATE NOSTR_CHANNEL_ENFORCE_POW2_CAP=1)
endif()

# Optional arch-specific short-wait hints
option(GO_CHANNEL_X86_TPAUSE "Use x86 WAITPKG TPAUSE for short waits" OFF)
if(GO_CHANNEL_X86_TPAUSE)
  target_compile_definitions(nostrgo PRIVATE NOSTR_X86_TPAUSE=1)
  if(CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64|amd64|i.86")
    target_compile_options(nostrgo PRIVATE -mwaitpkg)
  endif()
endif()

option(GO_CHANNEL_ARM_WFE "Use ARM WFE/SEV for short waits and wakeups" OFF)
if(GO_CHANNEL_ARM_WFE)
  target_compile_definitions(nostrgo PRIVATE NOSTR_ARM_WFE=1)
endif()

apply_warnings(nostrgo)
apply_libgo_optimizations(nostrgo)

# Optional LTO for libgo
if(GO_ENABLE_LTO)
  check_ipo_supported(RESULT ipo_supported OUTPUT ipo_error)
  if(ipo_supported)
    set_property(TARGET nostrgo PROPERTY INTERPROCEDURAL_OPTIMIZATION TRUE)
  else()
    check_c_compiler_flag("-flto" HAS_FLTO)
    if(HAS_FLTO)
      target_compile_options(nostrgo PRIVATE -flto)
      target_link_options(nostrgo PRIVATE -flto)
    endif()
  endif()
endif()

# nsync is resolved centrally by cmake/FindOrVendorNsync.cmake (system or
# vendored via the third_party/nsync submodule).  NSYNC_LIB / NSYNC_INCLUDE_DIR
# are populated there; the ``nostrc::nsync`` INTERFACE target bundles both.
# Guard here so this file also works when configured standalone
# (add_subdirectory(libgo) without the parent CMakeLists including the module).
if(NOT DEFINED _NOSTR_FIND_OR_VENDOR_NSYNC_DONE)
  list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_LIST_DIR}/../cmake")
  include(FindOrVendorNsync)
endif()

# nsync's compiler dispatch recognizes Clang but not Apple's compiler ID.
# Without this header it falls back to POSIX THREAD_LOCAL (empty), and its
# waiter destructor races on a process-global pointer under TSan.
if(NOSTRC_NSYNC_VENDORED AND CMAKE_C_COMPILER_ID STREQUAL "AppleClang")
  get_target_property(_libgo_nsync_source_dir nsync SOURCE_DIR)
  target_include_directories(nsync BEFORE PRIVATE "${_libgo_nsync_source_dir}/platform/clang")
endif()

# Include the nsync headers directory-wide for the many test/example targets.
include_directories(${NSYNC_INCLUDE_DIR})

# When building libgo as a shared library, we must link nsync directly;
# otherwise undefined symbols (nsync_*) will fail the link step.
# Expose nsync to consumers as PUBLIC so downstreams inherit it via CMake.
# nsync contains C++ objects (pthread_key_win32.cc on Windows); when linking
# via a C compiler the C++ runtime must be added explicitly.
if(WIN32)
  target_link_libraries(nostrgo PUBLIC nostrc::nsync pthread stdc++)
else()
  target_link_libraries(nostrgo PUBLIC nostrc::nsync pthread)
endif()

# When nsync is vendored (statically built from third_party/nsync) and
# libnostrgo itself is a shared library, force-load ALL nsync object files
# into libnostrgo.so so downstream consumers get the full nsync API via
# ``-lnostrgo`` and no DT_NEEDED entry for libnsync.so is produced.  In the
# system-nsync mode this branch is a no-op; the DT_NEEDED libnsync.so entry
# is the expected behaviour there.
get_target_property(_nostrgo_type nostrgo TYPE)
if(NOSTRC_NSYNC_VENDORED AND _nostrgo_type STREQUAL "SHARED_LIBRARY")
  if(APPLE)
    target_link_options(nostrgo PRIVATE "-Wl,-force_load,$<TARGET_FILE:nsync>")
  elseif(NOT WIN32)
    target_link_options(nostrgo PRIVATE
      -Wl,--whole-archive $<TARGET_FILE:nsync> -Wl,--no-whole-archive)
  endif()
endif()
set_property(TARGET nostrgo PROPERTY POSITION_INDEPENDENT_CODE ON)
# SYSTEM: with a system nsync this is the package prefix's include dir
# (/opt/homebrew/include, /usr/local/include), which may also hold an older
# installed nostrc; as a plain -I it shadowed the in-tree headers of every
# consumer. -isystem is searched after all -I directories.
target_include_directories(nostrgo SYSTEM PUBLIC ${NSYNC_INCLUDE_DIR})

# Create the test executables for channels and contexts
add_executable(go_context_cancel_test tests/go_context_cancel_test.c)
add_executable(go_context_background_test tests/go_context_background_test.c)
add_executable(go_channel_test tests/go_channel_test.c)
add_executable(go_context_timeout_test tests/go_context_timeout_test.c)
add_executable(go_ticker_test tests/go_ticker_test.c)
add_executable(go_select_test tests/go_select_test.c)
add_executable(go_wait_group_test tests/go_wait_group_test.c)
add_executable(go_channel_close_test tests/go_channel_close_test.c)
add_executable(go_select_multi_test tests/go_select_multi_test.c)
add_executable(go_channel_stress_test tests/go_channel_stress_test.c)
add_executable(go_context_stress_test tests/go_context_stress_test.c)
add_executable(error_test tests/error_test.c)
add_executable(refptr_test tests/refptr_test.c)
add_executable(hash_map_test2 tests/hash_map_test2.c)
add_executable(int_array_test tests/int_array_test.c)
add_executable(string_array_test tests/string_array_test.c)
add_executable(long_adder_stress_test tests/long_adder_stress_test.c)
add_executable(go_select_closed_test tests/go_select_closed_test.c)
add_executable(go_select_cancel_test tests/go_select_cancel_test.c)
add_executable(go_channel_wakeup_test tests/go_channel_wakeup_test.c)
target_link_libraries(go_channel_wakeup_test PRIVATE libgo ${NSYNC_LIB} pthread)
apply_warnings(go_channel_wakeup_test)
add_test(NAME GoChannelWakeupTest COMMAND go_channel_wakeup_test)
set_tests_properties(GoChannelWakeupTest PROPERTIES TIMEOUT 20)
add_executable(go_channel_mpmc_slot_test tests/go_channel_mpmc_slot_test.c)

# Link the context library to each test
target_link_libraries(go_context_cancel_test PRIVATE libgo ${NSYNC_LIB} pthread)
target_link_libraries(go_context_background_test PRIVATE libgo ${NSYNC_LIB} pthread)
target_link_libraries(go_channel_test PRIVATE libgo ${NSYNC_LIB} pthread)
target_link_libraries(go_context_timeout_test PRIVATE libgo ${NSYNC_LIB} pthread)
target_link_libraries(go_ticker_test PRIVATE libgo ${NSYNC_LIB} pthread)
target_link_libraries(go_wait_group_test PRIVATE libgo ${NSYNC_LIB} pthread)
target_link_libraries(go_select_test PRIVATE libgo ${NSYNC_LIB} pthread)
target_link_libraries(go_select_multi_test PRIVATE libgo ${NSYNC_LIB} pthread)
target_link_libraries(go_channel_stress_test PRIVATE libgo ${NSYNC_LIB} pthread)
target_link_libraries(go_context_stress_test PRIVATE libgo ${NSYNC_LIB} pthread)
target_link_libraries(go_channel_close_test PRIVATE libgo ${NSYNC_LIB} pthread)
target_link_libraries(go_select_closed_test PRIVATE libgo ${NSYNC_LIB} pthread)
target_link_libraries(go_select_cancel_test PRIVATE libgo ${NSYNC_LIB} pthread)
target_link_libraries(go_channel_mpmc_slot_test PRIVATE libgo ${NSYNC_LIB} pthread)
target_link_libraries(error_test PRIVATE libgo ${NSYNC_LIB} pthread)
target_link_libraries(refptr_test PRIVATE libgo ${NSYNC_LIB} pthread)
target_link_libraries(hash_map_test2 PRIVATE libgo ${NSYNC_LIB} pthread)
target_link_libraries(int_array_test PRIVATE libgo ${NSYNC_LIB} pthread)
target_link_libraries(string_array_test PRIVATE libgo ${NSYNC_LIB} pthread)
target_link_libraries(long_adder_stress_test PRIVATE libgo ${NSYNC_LIB} pthread)

apply_warnings(error_test)
apply_warnings(refptr_test)
apply_warnings(hash_map_test2)
apply_warnings(int_array_test)
apply_warnings(string_array_test)
apply_warnings(long_adder_stress_test)
apply_warnings(go_context_cancel_test)
apply_warnings(go_context_background_test)
apply_warnings(go_channel_test)
apply_warnings(go_context_timeout_test)
apply_warnings(go_wait_group_test)
apply_warnings(go_select_test)
apply_warnings(go_select_multi_test)
apply_warnings(go_channel_stress_test)
apply_warnings(go_context_stress_test)
apply_warnings(go_ticker_test)
apply_warnings(go_channel_close_test)
apply_warnings(go_select_closed_test)
apply_warnings(go_select_cancel_test)
apply_warnings(go_channel_mpmc_slot_test)


# Ensure usleep is declared on Linux/glibc builds for test targets
if(UNIX AND NOT APPLE)
  target_compile_definitions(go_wait_group_test PRIVATE _XOPEN_SOURCE=700)
  target_compile_definitions(go_select_test PRIVATE _XOPEN_SOURCE=700)
  target_compile_definitions(go_ticker_test PRIVATE _XOPEN_SOURCE=700)
  target_compile_definitions(go_channel_close_test PRIVATE _XOPEN_SOURCE=700)
  target_compile_definitions(go_select_multi_test PRIVATE _XOPEN_SOURCE=700)
endif()


# Add tests to CTest
add_test(NAME GoContextCancelTest COMMAND go_context_cancel_test)
add_test(NAME GoContextBackgroundTest COMMAND go_context_background_test)
add_test(NAME GoChannelTest COMMAND go_channel_test)
add_test(NAME GoContextTimeoutTest COMMAND go_context_timeout_test)
add_test(NAME GoTickerTest COMMAND go_ticker_test)
add_test(NAME GoSelectTest COMMAND go_select_test)
add_test(NAME GoWaitGroupTest COMMAND go_wait_group_test)
add_test(NAME GoChannelCloseTest COMMAND go_channel_close_test)
add_test(NAME GoSelectMultiTest COMMAND go_select_multi_test)
add_test(NAME GoChannelStressTest COMMAND go_channel_stress_test)
add_test(NAME GoContextStressTest COMMAND go_context_stress_test)
add_test(NAME GoSelectClosedTest COMMAND go_select_closed_test)
add_test(NAME GoSelectCancelTest COMMAND go_select_cancel_test)
add_test(NAME GoChannelMpmcSlotTest COMMAND go_channel_mpmc_slot_test)
# Fixed work determines success; CTest alone bounds a deadlock on slow sanitizer hosts.
set_tests_properties(GoChannelMpmcSlotTest PROPERTIES TIMEOUT 120)

# Register utility tests
add_test(NAME GoErrorTest COMMAND error_test)
add_test(NAME GoRefPtrTest COMMAND refptr_test)
add_test(NAME GoHashMapTest2 COMMAND hash_map_test2)
add_test(NAME GoIntArrayTest COMMAND int_array_test)
add_test(NAME GoStringArrayTest COMMAND string_array_test)
add_test(NAME GoLongAdderStressTest COMMAND long_adder_stress_test)
set_tests_properties(GoLongAdderStressTest PROPERTIES TIMEOUT 45)

# Optionally, set timeout for each test (in seconds)
set_tests_properties(GoContextCancelTest PROPERTIES TIMEOUT 10)
set_tests_properties(GoChannelTest PROPERTIES TIMEOUT 10)
set_tests_properties(GoContextTimeoutTest PROPERTIES TIMEOUT 10)
set_tests_properties(GoTickerTest PROPERTIES TIMEOUT 30)
set_tests_properties(GoSelectTest PROPERTIES TIMEOUT 10)
set_tests_properties(GoWaitGroupTest PROPERTIES TIMEOUT 10)
set_tests_properties(GoChannelCloseTest PROPERTIES TIMEOUT 10)
set_tests_properties(GoSelectMultiTest PROPERTIES TIMEOUT 10)
set_tests_properties(GoChannelStressTest PROPERTIES TIMEOUT 120)
set_tests_properties(GoContextStressTest PROPERTIES TIMEOUT 30)

# Under TSAN, executions are significantly slower; bump a few timeouts
if (GO_ENABLE_TSAN)
  set_tests_properties(GoTickerTest PROPERTIES TIMEOUT 120)
  set_tests_properties(GoChannelStressTest PROPERTIES TIMEOUT 180)
  set_tests_properties(GoSelectTest PROPERTIES TIMEOUT 60)
  set_tests_properties(GoChannelCloseTest PROPERTIES TIMEOUT 60)
  set_tests_properties(GoSelectMultiTest PROPERTIES TIMEOUT 60)
endif()

# Under ASAN/UBSAN, allow more time for the stress test as well
if (GO_ENABLE_ASAN OR GO_ENABLE_UBSAN)
  set_tests_properties(GoChannelStressTest PROPERTIES TIMEOUT 180)
endif()


# Optionally, you can specify installation rules

# pkg-config generation. D-3: the installed .pc is `libnostrgo.pc` with
# `Libs: -lnostrgo` and `Name: libnostrgo`. A one-release compat symlink
# `libgo.pc -> libnostrgo.pc` is installed alongside it so consumers on the
# old spelling keep working during the transition.
set(LIBNOSTRGO_PKGCONF "${CMAKE_CURRENT_BINARY_DIR}/libnostrgo.pc")
# Shared libnostrgo folds in vendored nsync; a static archive does not.
set(LIBNOSTRGO_PC_NSYNC_CFLAGS "")
if(NOSTRC_NSYNC_VENDORED)
  file(GLOB _libgo_nsync_public_headers "${NSYNC_INCLUDE_DIR}/nsync*.h")
  install(FILES ${_libgo_nsync_public_headers}
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR} COMPONENT Development)
  if(_nostrgo_type STREQUAL "STATIC_LIBRARY")
    install(FILES "$<TARGET_FILE:nsync>"
      DESTINATION ${CMAKE_INSTALL_LIBDIR}
      RENAME "${CMAKE_STATIC_LIBRARY_PREFIX}nostr-nsync-private${CMAKE_STATIC_LIBRARY_SUFFIX}")
    set(LIBNOSTRGO_PC_NSYNC_LIB "-lnostr-nsync-private ")
  else()
    set(LIBNOSTRGO_PC_NSYNC_LIB "")
  endif()
else()
  get_filename_component(_libgo_nsync_libdir "${NSYNC_LIB}" DIRECTORY)
  set(LIBNOSTRGO_PC_NSYNC_LIB "-L${_libgo_nsync_libdir} -lnsync ")
  # channel/context/select public headers include nsync.h.
  set(LIBNOSTRGO_PC_NSYNC_CFLAGS "-I${NSYNC_INCLUDE_DIR}")
endif()
if(WIN32)
  string(APPEND LIBNOSTRGO_PC_NSYNC_LIB "-lstdc++ ")
endif()
file(RELATIVE_PATH LIBNOSTRGO_PC_PREFIX_RELATIVE
  "${CMAKE_INSTALL_FULL_LIBDIR}/pkgconfig" "${CMAKE_INSTALL_PREFIX}")
set(LIBNOSTRGO_PC_LIBDIR "${CMAKE_INSTALL_LIBDIR}")
if(NOT IS_ABSOLUTE "${LIBNOSTRGO_PC_LIBDIR}")
  set(LIBNOSTRGO_PC_LIBDIR "\${exec_prefix}/${LIBNOSTRGO_PC_LIBDIR}")
endif()
set(LIBNOSTRGO_PC_INCLUDEDIR "${CMAKE_INSTALL_INCLUDEDIR}")
if(NOT IS_ABSOLUTE "${LIBNOSTRGO_PC_INCLUDEDIR}")
  set(LIBNOSTRGO_PC_INCLUDEDIR "\${prefix}/${LIBNOSTRGO_PC_INCLUDEDIR}")
endif()
configure_file(
  "${CMAKE_CURRENT_SOURCE_DIR}/libnostrgo.pc.in"
  "${LIBNOSTRGO_PKGCONF}"
  @ONLY)
install(FILES "${LIBNOSTRGO_PKGCONF}"
  DESTINATION "${CMAKE_INSTALL_LIBDIR}/pkgconfig")
install(CODE "
  set(_pcdir \"\$ENV{DESTDIR}\${CMAKE_INSTALL_PREFIX}/${CMAKE_INSTALL_LIBDIR}/pkgconfig\")
  file(MAKE_DIRECTORY \"\${_pcdir}\")
  execute_process(COMMAND \"${CMAKE_COMMAND}\" -E create_symlink
    libnostrgo.pc \"\${_pcdir}/libgo.pc\")
")

# Examples (skip on Windows — chan_bench uses setenv and other POSIX-only APIs)
if(NOT WIN32)
add_executable(go_select_demo examples/go_select_demo.c)
target_link_libraries(go_select_demo PRIVATE libgo ${NSYNC_LIB} pthread)
if(UNIX)
  target_compile_definitions(go_select_demo PRIVATE _POSIX_C_SOURCE=200809L)
endif()
add_executable(go_context_demo examples/go_context_demo.c)
target_link_libraries(go_context_demo PRIVATE libgo ${NSYNC_LIB} pthread)
if(UNIX)
  target_compile_definitions(go_context_demo PRIVATE _POSIX_C_SOURCE=200809L)
endif()
add_executable(go_ticker_demo examples/go_ticker_demo.c)
target_link_libraries(go_ticker_demo PRIVATE libgo ${NSYNC_LIB} pthread)
if(UNIX)
  target_compile_definitions(go_ticker_demo PRIVATE _POSIX_C_SOURCE=200809L)
endif()
add_executable(error_demo examples/error_demo.c)
add_executable(refptr_demo examples/refptr_demo.c)
add_executable(hash_map_demo examples/hash_map_demo.c)
add_executable(arrays_demo examples/arrays_demo.c)
add_executable(long_adder_demo examples/long_adder_demo.c)
add_executable(chan_bench examples/chan_bench.c)
target_link_libraries(error_demo PRIVATE libgo ${NSYNC_LIB} pthread)
target_link_libraries(refptr_demo PRIVATE libgo ${NSYNC_LIB} pthread)
target_link_libraries(hash_map_demo PRIVATE libgo ${NSYNC_LIB} pthread)
target_link_libraries(arrays_demo PRIVATE libgo ${NSYNC_LIB} pthread)
target_link_libraries(long_adder_demo PRIVATE libgo ${NSYNC_LIB} pthread)
target_link_libraries(chan_bench PRIVATE libgo ${NSYNC_LIB} pthread)
endif() # NOT WIN32 — skip examples
# Intentionally do not apply warnings-as-errors to examples to keep demos buildable across toolchains
install(TARGETS nostrgo
  ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}"
  LIBRARY DESTINATION "${CMAKE_INSTALL_LIBDIR}"
  RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")

# Install the public umbrella and its transitive header closure. Internal fiber
# hooks and the version-header template remain build-tree implementation inputs.
install(FILES
  include/go.h include/blocking_executor.h include/channel.h include/context.h
  include/counter.h include/error.h include/go_auto.h include/gtime.h
  include/hash_map.h include/int_array.h include/refptr.h include/select.h
  include/string_array.h include/ticker.h include/wait_group.h
  DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}")

###############################################
# Fiber runtime (separate library): go_fiber  #
###############################################

# The fiber runtime switches contexts with platform assembly (or ucontext on
# the portable path) and polls with epoll/kqueue. Windows uses the Fibers API
# for contexts and an I/O completion port with overlapped Winsock calls for
# I/O (context_win32.c, netpoll_iocp.c, io_win32.c).
option(GOF_PORTABLE_CONTEXT "Use portable setjmp/longjmp for fiber context" OFF)
option(GOF_ENABLE_TRACING "Enable lightweight tracing in go_fiber" OFF)

set(GOF_FIBER_DIR ${CMAKE_CURRENT_SOURCE_DIR}/fiber)
set(GOF_PUBLIC_INC ${GOF_FIBER_DIR}/include)

set(GOF_COMMON_SOURCES
  ${GOF_FIBER_DIR}/sched/api.c
  ${GOF_FIBER_DIR}/sched/sched.c
  ${GOF_FIBER_DIR}/sched/park.c
  ${GOF_FIBER_DIR}/sched/fiber_hooks_impl.c
  ${GOF_FIBER_DIR}/sched/stats.c
  ${GOF_FIBER_DIR}/sched/thread_name.c
  ${GOF_FIBER_DIR}/sched/idle_kqueue.c
  ${GOF_FIBER_DIR}/sched/idle_epoll.c
  ${GOF_FIBER_DIR}/stack/stack.c
  ${GOF_FIBER_DIR}/chan/chan.c
  ${GOF_FIBER_DIR}/io/io.c
  ${GOF_FIBER_DIR}/io/netpoll_epoll.c
  ${GOF_FIBER_DIR}/io/netpoll_kqueue.c
  ${GOF_FIBER_DIR}/io/netpoll_iocp.c
  ${GOF_FIBER_DIR}/timers/timer_bridge.c
  ${GOF_FIBER_DIR}/debug/trace.c
  ${GOF_FIBER_DIR}/debug/introspect.c
)

if(WIN32)
  list(APPEND GOF_COMMON_SOURCES
    ${GOF_FIBER_DIR}/context/context_win32.c
    ${GOF_FIBER_DIR}/io/io_win32.c)
elseif(GOF_PORTABLE_CONTEXT)
  # Prevent deprecated portable context on macOS
  if(CMAKE_SYSTEM_NAME STREQUAL "Darwin")
    message(FATAL_ERROR "GOF_PORTABLE_CONTEXT is not supported on macOS; use assembly backends. Set GOF_PORTABLE_CONTEXT=OFF.")
  endif()
  list(APPEND GOF_COMMON_SOURCES ${GOF_FIBER_DIR}/context/context_portable.c)
else()
  # Prefer assembly backend where supported. Provide Darwin/arm64 and Darwin/x86_64 backends.
  if(CMAKE_SYSTEM_NAME STREQUAL "Darwin" AND CMAKE_SYSTEM_PROCESSOR MATCHES "aarch64|arm64")
    list(APPEND GOF_COMMON_SOURCES
      ${GOF_FIBER_DIR}/context/context_arm64.S
      ${GOF_FIBER_DIR}/context/context_asm.c)
  elseif(CMAKE_SYSTEM_NAME STREQUAL "Darwin" AND CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64|amd64")
    list(APPEND GOF_COMMON_SOURCES
      ${GOF_FIBER_DIR}/context/context_x86_64.S
      ${GOF_FIBER_DIR}/context/context_asm.c)
  elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64|amd64")
    list(APPEND GOF_COMMON_SOURCES
      ${GOF_FIBER_DIR}/context/context_x86_64_linux.S
      ${GOF_FIBER_DIR}/context/context_asm.c)
  elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_SYSTEM_PROCESSOR MATCHES "aarch64|arm64")
    list(APPEND GOF_COMMON_SOURCES
      ${GOF_FIBER_DIR}/context/context_arm64_linux.S
      ${GOF_FIBER_DIR}/context/context_asm.c)
  else()
    # Fallback to portable backend on unsupported platforms to keep builds working.
    list(APPEND GOF_COMMON_SOURCES ${GOF_FIBER_DIR}/context/context_portable.c)
  endif()
endif()

add_library(go_fiber STATIC ${GOF_COMMON_SOURCES})
# Initialization registers both spawn and channel hooks in core libgo. Carry
# that dependency even for consumers with no direct channel/select references;
# single-pass archive linkers need core libgo after go_fiber as well.
target_link_libraries(go_fiber PUBLIC libgo)
if(WIN32)
  # Winsock (WSARecvMsg/ConnectEx/AcceptEx come through WSAIoctl).
  target_link_libraries(go_fiber PUBLIC ws2_32 mswsock)
endif()
target_include_directories(go_fiber PUBLIC ${GOF_PUBLIC_INC}
  PRIVATE ${GOF_FIBER_DIR})
nostrc_library_visibility(go_fiber GO_FIBER_API libgo/fiber-export.h "${CMAKE_INSTALL_INCLUDEDIR}/libgo")
if(GOF_PORTABLE_CONTEXT)
  target_compile_definitions(go_fiber PUBLIC GOF_PORTABLE_CONTEXT=1)
else()
  target_compile_definitions(go_fiber PUBLIC GOF_PORTABLE_CONTEXT=0)
endif()
apply_warnings(go_fiber)

# Propagate GOF_DEBUG to the fiber library build only
if(GOF_DEBUG)
  target_compile_definitions(go_fiber PRIVATE GOF_DEBUG=1)
endif()

if(GOF_ENABLE_TRACING)
  target_compile_definitions(go_fiber PRIVATE GOF_ENABLE_TRACING=1)
endif()

# Platform switches for netpoll
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  target_compile_definitions(go_fiber PRIVATE GOF_NETPOLL_EPOLL=1)
elseif(CMAKE_SYSTEM_NAME STREQUAL "Darwin")
  target_compile_definitions(go_fiber PRIVATE GOF_NETPOLL_KQUEUE=1)
elseif(CMAKE_SYSTEM_NAME STREQUAL "Windows")
  target_compile_definitions(go_fiber PRIVATE GOF_NETPOLL_IOCP=1)
endif()

# Real core-channel waits, including the historically unsafe archive order.
add_executable(go_fiber_hook_linkorder_test tests/go_fiber_hook_linkorder_test.c)
target_link_libraries(go_fiber_hook_linkorder_test PRIVATE libgo go_fiber ${NSYNC_LIB})
apply_warnings(go_fiber_hook_linkorder_test)
add_test(NAME GoFiberHookLinkorderTest COMMAND go_fiber_hook_linkorder_test)
set_tests_properties(GoFiberHookLinkorderTest PROPERTIES TIMEOUT 10)

# Spawn-only consumers must also resolve the registration objects, even when
# no channel/select call pulled them out of core libgo on its first scan.
add_executable(go_fiber_spawn_linkorder_test fiber/tests/test_basic.c)
target_link_libraries(go_fiber_spawn_linkorder_test PRIVATE libgo go_fiber)
apply_warnings(go_fiber_spawn_linkorder_test)
add_test(NAME GoFiberSpawnLinkorderTest COMMAND go_fiber_spawn_linkorder_test)
set_tests_properties(GoFiberSpawnLinkorderTest PROPERTIES TIMEOUT 10)

add_executable(gof_test_tsan_migration fiber/tests/test_tsan_migration.c)
target_link_libraries(gof_test_tsan_migration PRIVATE go_fiber libgo ${NSYNC_LIB})
apply_warnings(gof_test_tsan_migration)
add_test(NAME GoFiberTsanMigrationTest COMMAND gof_test_tsan_migration)
set_tests_properties(GoFiberTsanMigrationTest PROPERTIES TIMEOUT 30)

add_executable(gof_test_tsan_worker_errno fiber/tests/test_tsan_worker_errno.c)
target_link_libraries(gof_test_tsan_worker_errno PRIVATE go_fiber libgo ${NSYNC_LIB})
apply_warnings(gof_test_tsan_worker_errno)
add_test(NAME GoFiberTsanWorkerErrnoTest COMMAND gof_test_tsan_worker_errno)
set_tests_properties(GoFiberTsanWorkerErrnoTest PROPERTIES TIMEOUT 30)
# Opt-in placement and wake statistics (nostrc-u19cz.23).
add_executable(gof_test_sched_stats fiber/tests/test_sched_stats.c)
target_link_libraries(gof_test_sched_stats PRIVATE go_fiber libgo ${NSYNC_LIB})
apply_warnings(gof_test_sched_stats)
add_test(NAME GoFiberSchedStatsTest COMMAND gof_test_sched_stats)
set_tests_properties(GoFiberSchedStatsTest PROPERTIES TIMEOUT 30)
if(COMMAND nostrc_describe_test)
  nostrc_describe_test(GoFiberSchedStatsTest OWNER libgo TARGETS gof_test_sched_stats)
endif()
# libgo's TLS keys exist before any thread can race another library's first
# pthread_key_create (nostrc-zeewl: winpthreads can hand both the same key).
# Each round is a fresh child process.
add_executable(gof_test_tls_key_race fiber/tests/test_tls_key_race.c)
target_link_libraries(gof_test_tls_key_race PRIVATE go_fiber libgo ${NSYNC_LIB})
apply_warnings(gof_test_tls_key_race)
add_test(NAME GoFiberTlsKeyRaceTest COMMAND gof_test_tls_key_race)
set_tests_properties(GoFiberTlsKeyRaceTest PROPERTIES TIMEOUT 120)
if(COMMAND nostrc_describe_test)
  nostrc_describe_test(GoFiberTlsKeyRaceTest OWNER libgo TARGETS gof_test_tls_key_race)
endif()
# The pre-init worker/poller presets win over the environment (nostrc-u3hqy).
add_executable(gof_test_sched_presets fiber/tests/test_sched_presets.c)
target_link_libraries(gof_test_sched_presets PRIVATE go_fiber libgo ${NSYNC_LIB})
apply_warnings(gof_test_sched_presets)
add_test(NAME GoFiberSchedPresetsTest COMMAND gof_test_sched_presets)
set_tests_properties(GoFiberSchedPresetsTest PROPERTIES TIMEOUT 30)

foreach(_case io_idle background_lifecycle)
  add_executable(gof_test_${_case} fiber/tests/test_${_case}.c)
  target_link_libraries(gof_test_${_case} PRIVATE go_fiber libgo ${NSYNC_LIB})
  apply_warnings(gof_test_${_case})
endforeach()
foreach(_workers 1 4)
  foreach(_pair "IoIdle|io_idle" "BackgroundLifecycle|background_lifecycle")
    string(REPLACE "|" ";" _pair "${_pair}")
    list(GET _pair 0 _name)
    list(GET _pair 1 _case)
    set(_test "GoFiber${_name}TestW${_workers}")
    add_test(NAME ${_test} COMMAND gof_test_${_case})
    set_tests_properties(${_test} PROPERTIES TIMEOUT 60
                         ENVIRONMENT "GOF_NWORKERS=${_workers}")
    if(COMMAND nostrc_describe_test)
      nostrc_describe_test(${_test} OWNER libgo TARGETS gof_test_${_case})
    endif()
  endforeach()
endforeach()

# Simple unit tests for go_fiber (standalone binaries with asserts)
add_executable(gof_test_basic fiber/tests/test_basic.c)
add_executable(gof_test_context fiber/tests/test_context.c)
add_executable(gof_test_chan fiber/tests/test_chan.c)
add_executable(gof_test_chan_ext fiber/tests/test_chan_ext.c)
add_executable(gof_test_io fiber/tests/test_io.c)
add_executable(gof_test_io_deadlock fiber/tests/test_io_deadlock.c)
add_executable(gof_test_io_timeout fiber/tests/test_io_timeout.c)
add_executable(gof_test_starvation fiber/tests/test_starvation.c)
target_link_libraries(gof_test_basic PRIVATE go_fiber libgo ${NSYNC_LIB})
target_link_libraries(gof_test_context PRIVATE go_fiber libgo ${NSYNC_LIB})
target_link_libraries(gof_test_chan PRIVATE go_fiber libgo ${NSYNC_LIB})
target_link_libraries(gof_test_chan_ext PRIVATE go_fiber libgo ${NSYNC_LIB})
target_link_libraries(gof_test_io PRIVATE go_fiber libgo ${NSYNC_LIB})
target_link_libraries(gof_test_io_deadlock PRIVATE go_fiber libgo ${NSYNC_LIB})
target_link_libraries(gof_test_io_timeout PRIVATE go_fiber libgo ${NSYNC_LIB})
target_link_libraries(gof_test_starvation PRIVATE go_fiber libgo ${NSYNC_LIB})
apply_warnings(gof_test_basic)
apply_warnings(gof_test_context)
apply_warnings(gof_test_chan)
apply_warnings(gof_test_chan_ext)
apply_warnings(gof_test_io)
apply_warnings(gof_test_io_deadlock)
apply_warnings(gof_test_io_timeout)
apply_warnings(gof_test_starvation)

add_test(NAME GoFiberBasicTest COMMAND gof_test_basic)
add_test(NAME GoFiberContextTest COMMAND gof_test_context)
add_test(NAME GoFiberChanTest COMMAND gof_test_chan)
# nostrc-y1y8n regression: unbuffered channel fed from an OS thread with
# multiple workers (targeted wake must reach the right worker).
add_test(NAME GoFiberChanExtTest COMMAND gof_test_chan_ext)
add_test(NAME GoFiberIoTest COMMAND gof_test_io)
add_test(NAME GoFiberIoDeadlockTest COMMAND gof_test_io_deadlock)
add_test(NAME GoFiberIoTimeoutTest COMMAND gof_test_io_timeout)
add_test(NAME GoFiberStarvationTest COMMAND gof_test_starvation)

# Multi-worker variants (nostrc-e08s7): the single-worker defaults never
# exercise cross-worker wake/park paths — including the shutdown hang where
# idle workers were never signaled when the last fiber finished.
add_test(NAME GoFiberBasicTestW4 COMMAND gof_test_basic)
add_test(NAME GoFiberChanTestW4 COMMAND gof_test_chan)
add_test(NAME GoFiberChanExtTestW4 COMMAND gof_test_chan_ext)
add_test(NAME GoFiberIoTimeoutTestW4 COMMAND gof_test_io_timeout)
add_test(NAME GoFiberIoDeadlockTestW4 COMMAND gof_test_io_deadlock)
add_test(NAME GoFiberStarvationTestW4 COMMAND gof_test_starvation)
set_tests_properties(GoFiberBasicTestW4 GoFiberChanTestW4
                     GoFiberIoTimeoutTestW4 GoFiberStarvationTestW4
                     GoFiberIoDeadlockTestW4 GoFiberChanExtTestW4
                     PROPERTIES ENVIRONMENT "GOF_NWORKERS=4")

# Set short timeouts for fiber tests to catch hangs
set_tests_properties(GoFiberBasicTest PROPERTIES TIMEOUT 10)
set_tests_properties(GoFiberContextTest PROPERTIES TIMEOUT 10)
set_tests_properties(GoFiberChanTest PROPERTIES TIMEOUT 15)
set_tests_properties(GoFiberChanExtTest PROPERTIES TIMEOUT 15)
set_tests_properties(GoFiberChanExtTestW4 PROPERTIES TIMEOUT 15)
set_tests_properties(GoFiberIoTest PROPERTIES TIMEOUT 10)
set_tests_properties(GoFiberIoDeadlockTest PROPERTIES TIMEOUT 15)
set_tests_properties(GoFiberIoDeadlockTestW4 PROPERTIES TIMEOUT 15)
set_tests_properties(GoFiberIoTimeoutTest PROPERTIES TIMEOUT 2)
set_tests_properties(GoFiberStarvationTest PROPERTIES TIMEOUT 20)
set_tests_properties(GoFiberBasicTestW4 PROPERTIES TIMEOUT 10)
set_tests_properties(GoFiberChanTestW4 PROPERTIES TIMEOUT 15)
set_tests_properties(GoFiberIoTimeoutTestW4 PROPERTIES TIMEOUT 2)
set_tests_properties(GoFiberStarvationTestW4 PROPERTIES TIMEOUT 20)

# Late TSAN-specific timeout adjustment for fiber tests (after tests are defined)
if (GO_ENABLE_TSAN)
  set_tests_properties(GoFiberIoTimeoutTest PROPERTIES TIMEOUT 10)
  set_tests_properties(GoFiberIoTimeoutTestW4 PROPERTIES TIMEOUT 10)
endif()

# Scale heavy tests under sanitizers via compile-time definitions (no in-source detection)
if (GO_ENABLE_TSAN)
  # Make stress test lighter and allow ticker more time under TSAN
  target_compile_definitions(go_channel_stress_test PRIVATE PRODUCERS=1 CONSUMERS=1 ITEMS_PER_PROD=50)
  # Faster tick and longer max wait to tolerate TSAN scheduling perturbation
  target_compile_definitions(go_ticker_test PRIVATE MAX_TICK_WAIT_MS=8000 TICK_MS=10)
  set_tests_properties(GoChannelStressTest PROPERTIES TIMEOUT 20)
  # Increase internal sleep delays for TSAN overhead in select/close tests
  target_compile_definitions(go_select_test PRIVATE DELAY_MS=500)
  target_compile_definitions(go_channel_close_test PRIVATE DELAY_MS=500)
  target_compile_definitions(go_select_multi_test PRIVATE DELAY_MS=10 FAIRNESS_ITERATIONS=50)
elseif (GO_ENABLE_ASAN OR GO_ENABLE_UBSAN)
  # Match TSAN scaling under ASAN/UBSAN to avoid CI timeouts on macOS
  target_compile_definitions(go_channel_stress_test PRIVATE PRODUCERS=2 CONSUMERS=2 ITEMS_PER_PROD=200)
  target_compile_definitions(go_ticker_test PRIVATE MAX_TICK_WAIT_MS=8000 TICK_MS=10)
  set_tests_properties(GoChannelStressTest PROPERTIES TIMEOUT 20)
endif()

# Benchmarks (not added to CTest by default)
add_executable(gof_bench_yield fiber/bench/bench_yield.c)
add_executable(gof_bench_pingpong fiber/bench/bench_pingpong.c)
add_executable(gof_bench_sleep fiber/bench/bench_sleep.c)
target_link_libraries(gof_bench_yield PRIVATE go_fiber libgo ${NSYNC_LIB})
target_link_libraries(gof_bench_pingpong PRIVATE go_fiber libgo ${NSYNC_LIB})
target_link_libraries(gof_bench_sleep PRIVATE go_fiber libgo ${NSYNC_LIB})
apply_warnings(gof_bench_yield)
apply_warnings(gof_bench_pingpong)
apply_warnings(gof_bench_sleep)
if(NOT WIN32) # Unix socket pairs
  add_executable(gof_bench_poll_partition fiber/bench/bench_poll_partition.c)
  target_link_libraries(gof_bench_poll_partition PRIVATE go_fiber libgo ${NSYNC_LIB})
  apply_warnings(gof_bench_poll_partition)
  # Idle wake-bracket probe for fipsd/tests/perf_loopback.py --wake-bracket.
  add_executable(gof_bench_wake_bracket fiber/bench/bench_wake_bracket.c)
  target_link_libraries(gof_bench_wake_bracket PRIVATE go_fiber libgo ${NSYNC_LIB})
  apply_warnings(gof_bench_wake_bracket)
endif()

# Datagram/message I/O uses the same scheduler and both native poller backends.
add_executable(gof_test_io_datagram fiber/tests/test_io_datagram.c)
target_link_libraries(gof_test_io_datagram PRIVATE go_fiber libgo ${NSYNC_LIB})
apply_warnings(gof_test_io_datagram)
add_test(NAME GoFiberIoDatagramTest COMMAND gof_test_io_datagram)
add_test(NAME GoFiberIoDatagramTestW4 COMMAND gof_test_io_datagram)
set_tests_properties(GoFiberIoDatagramTest PROPERTIES
  TIMEOUT 15 ENVIRONMENT "GOF_NWORKERS=1")
set_tests_properties(GoFiberIoDatagramTestW4 PROPERTIES
  TIMEOUT 15 ENVIRONMENT "GOF_NWORKERS=4")
if(COMMAND nostrc_describe_test)
  nostrc_describe_test(GoFiberIoDatagramTest OWNER libgo TARGETS gof_test_io_datagram)
  nostrc_describe_test(GoFiberIoDatagramTestW4 OWNER libgo TARGETS gof_test_io_datagram)
endif()

# Real UDP/TCP loopback sockets, truncation, deadlines and owner-directed
# cancellation (including cancel racing an arriving datagram) on every poller.
add_executable(gof_test_io_loopback fiber/tests/test_io_loopback.c)
target_link_libraries(gof_test_io_loopback PRIVATE go_fiber libgo ${NSYNC_LIB})
apply_warnings(gof_test_io_loopback)
add_test(NAME GoFiberIoLoopbackTest COMMAND gof_test_io_loopback)
add_test(NAME GoFiberIoLoopbackTestW4 COMMAND gof_test_io_loopback)
set_tests_properties(GoFiberIoLoopbackTest PROPERTIES
  TIMEOUT 60 ENVIRONMENT "GOF_NWORKERS=1")
set_tests_properties(GoFiberIoLoopbackTestW4 PROPERTIES
  TIMEOUT 60 ENVIRONMENT "GOF_NWORKERS=4")
if(COMMAND nostrc_describe_test)
  nostrc_describe_test(GoFiberIoLoopbackTest OWNER libgo TARGETS gof_test_io_loopback)
  nostrc_describe_test(GoFiberIoLoopbackTestW4 OWNER libgo TARGETS gof_test_io_loopback)
endif()

# These pairs mirror the actual add_test COMMANDs, including W4 executions
# sharing targets. Explicit targets also resolve a fresh, not-yet-built tree
# (CTest omits commands whose executable does not exist yet).
foreach(_pair
    "GoContextCancelTest|go_context_cancel_test" "GoChannelTest|go_channel_test"
    "GoContextBackgroundTest|go_context_background_test"
    "GoContextTimeoutTest|go_context_timeout_test" "GoTickerTest|go_ticker_test"
    "GoSelectTest|go_select_test" "GoWaitGroupTest|go_wait_group_test"
    "GoChannelCloseTest|go_channel_close_test" "GoSelectMultiTest|go_select_multi_test"
    "GoChannelStressTest|go_channel_stress_test" "GoContextStressTest|go_context_stress_test"
    "GoSelectClosedTest|go_select_closed_test" "GoSelectCancelTest|go_select_cancel_test"
    "GoChannelMpmcSlotTest|go_channel_mpmc_slot_test" "GoErrorTest|error_test"
    "GoRefPtrTest|refptr_test" "GoHashMapTest2|hash_map_test2"
    "GoIntArrayTest|int_array_test" "GoStringArrayTest|string_array_test"
    "GoLongAdderStressTest|long_adder_stress_test"
    "GoFiberHookLinkorderTest|go_fiber_hook_linkorder_test"
    "GoFiberSpawnLinkorderTest|go_fiber_spawn_linkorder_test"
    "GoFiberTsanMigrationTest|gof_test_tsan_migration"
    "GoFiberTsanWorkerErrnoTest|gof_test_tsan_worker_errno"
    "GoFiberBasicTest|gof_test_basic" "GoFiberContextTest|gof_test_context"
    "GoFiberChanTest|gof_test_chan" "GoFiberChanExtTest|gof_test_chan_ext"
    "GoFiberIoTest|gof_test_io" "GoFiberIoDeadlockTest|gof_test_io_deadlock"
    "GoFiberIoTimeoutTest|gof_test_io_timeout" "GoFiberStarvationTest|gof_test_starvation"
    "GoFiberBasicTestW4|gof_test_basic" "GoFiberChanTestW4|gof_test_chan"
    "GoFiberChanExtTestW4|gof_test_chan_ext" "GoFiberIoTimeoutTestW4|gof_test_io_timeout"
    "GoFiberIoDeadlockTestW4|gof_test_io_deadlock" "GoFiberStarvationTestW4|gof_test_starvation")
  string(REPLACE "|" ";" _pair "${_pair}")
  list(GET _pair 0 _test)
  list(GET _pair 1 _target)
  if(COMMAND nostrc_describe_test AND TEST "${_test}")
    nostrc_describe_test("${_test}" OWNER libgo TARGETS "${_target}")
  endif()
endforeach()
# Refcounted snapshot swap (core libgo; independent of the fiber runtime).
target_sources(nostrgo PRIVATE src/swap.c)
install(FILES include/swap.h DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}")
add_executable(go_swap_test tests/go_swap_test.c)
target_link_libraries(go_swap_test PRIVATE libgo)
apply_warnings(go_swap_test)
add_test(NAME GoSwapTest COMMAND go_swap_test)
set_tests_properties(GoSwapTest PROPERTIES TIMEOUT 120)
if(COMMAND nostrc_describe_test)
  nostrc_describe_test(GoSwapTest OWNER libgo TARGETS go_swap_test)
endif()

add_executable(gof_test_sched_wake fiber/tests/test_sched_wake.c)
target_link_libraries(gof_test_sched_wake PRIVATE go_fiber)
apply_warnings(gof_test_sched_wake)
add_test(NAME GoFiberSchedWakeTest COMMAND gof_test_sched_wake)
set_tests_properties(GoFiberSchedWakeTest PROPERTIES TIMEOUT 10)
if(COMMAND nostrc_describe_test)
  nostrc_describe_test(GoFiberSchedWakeTest OWNER libgo TARGETS gof_test_sched_wake)
endif()

# Targeted readiness/channel wakes must reach one of many idle workers
# without relying on the old shared-condvar broadcast.
add_test(NAME GoFiberChanExtTestW8 COMMAND gof_test_chan_ext)
set_tests_properties(GoFiberChanExtTestW8 PROPERTIES TIMEOUT 30
  ENVIRONMENT "GOF_NWORKERS=8")
add_test(NAME GoFiberIoIdleMultiPollerTestW4 COMMAND gof_test_io_idle)
set_tests_properties(GoFiberIoIdleMultiPollerTestW4 PROPERTIES TIMEOUT 60
  ENVIRONMENT "GOF_NWORKERS=4;GOF_NPOLLERS=2")
if(COMMAND nostrc_describe_test)
  nostrc_describe_test(GoFiberChanExtTestW8 OWNER libgo TARGETS gof_test_chan_ext)
  nostrc_describe_test(GoFiberIoIdleMultiPollerTestW4 OWNER libgo TARGETS gof_test_io_idle)
endif()

if(NOT WIN32)
  add_executable(gof_test_io_owned fiber/tests/test_io_owned.c)
  target_link_libraries(gof_test_io_owned PRIVATE go_fiber)
  apply_warnings(gof_test_io_owned)
  add_test(NAME GoFiberIoOwnedTest COMMAND gof_test_io_owned)
  set_tests_properties(GoFiberIoOwnedTest PROPERTIES TIMEOUT 10)
  if(COMMAND nostrc_describe_test)
    nostrc_describe_test(GoFiberIoOwnedTest OWNER libgo TARGETS gof_test_io_owned)
  endif()
  # A poller wake returns the fiber to its worker whichever poller saw the
  # readiness (nostrc-u19cz.24). The presets set 4 workers and 3 pollers; the
  # environment repeats them for anyone reading the test list.
  add_executable(gof_test_poller_route fiber/tests/test_poller_route.c)
  target_link_libraries(gof_test_poller_route PRIVATE go_fiber libgo ${NSYNC_LIB})
  apply_warnings(gof_test_poller_route)
  add_test(NAME GoFiberPollerRouteTest COMMAND gof_test_poller_route)
  set_tests_properties(GoFiberPollerRouteTest PROPERTIES TIMEOUT 30
    ENVIRONMENT "GOF_NWORKERS=4;GOF_NPOLLERS=3")
  if(COMMAND nostrc_describe_test)
    nostrc_describe_test(GoFiberPollerRouteTest OWNER libgo TARGETS gof_test_poller_route)
  endif()
  # Darwin per-worker kqueue idle wait, GOF_IDLE_WAIT=kqueue (nostrc-u19cz.21).
  # Each scenario sets the variable itself; the rest also hold for Linux's
  # monotonic condvars. Earlier and Seam need workers idling in their own sets:
  # Darwin always, Linux only with GOF_POLL=worker (nostrc-u19cz.18), so Linux
  # runs those two in that mode rather than exiting 77 (nostrc-h3n5u.6).
  add_executable(gof_test_idle_wait fiber/tests/test_idle_wait.c)
  target_link_libraries(gof_test_idle_wait PRIVATE go_fiber libgo ${NSYNC_LIB})
  apply_warnings(gof_test_idle_wait)
  foreach(_pair "Skip|skip" "Deadline|deadline" "EarlierTimer|earlier" "Stop|stop"
                "StopBg|stop-bg" "Seam|seam")
    string(REPLACE "|" ";" _pair "${_pair}")
    list(GET _pair 0 _name)
    list(GET _pair 1 _scenario)
    add_test(NAME GoFiberIdleWait${_name}Test COMMAND gof_test_idle_wait ${_scenario})
    set_tests_properties(GoFiberIdleWait${_name}Test PROPERTIES TIMEOUT 60 SKIP_RETURN_CODE 77)
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND _scenario MATCHES "^(earlier|seam)$")
      set_tests_properties(GoFiberIdleWait${_name}Test PROPERTIES ENVIRONMENT "GOF_POLL=worker")
    endif()
    if(COMMAND nostrc_describe_test)
      nostrc_describe_test(GoFiberIdleWait${_name}Test OWNER libgo TARGETS gof_test_idle_wait)
    endif()
  endforeach()
  # Worker-owned netpoll, GOF_POLL=worker (nostrc-u19cz.18, design stage 2).
  # Each scenario sets the variable itself unless the environment chose.
  add_executable(gof_test_owned_poll fiber/tests/test_owned_poll.c)
  target_link_libraries(gof_test_owned_poll PRIVATE go_fiber libgo ${NSYNC_LIB})
  apply_warnings(gof_test_owned_poll)
  foreach(_pair "Idle|idle" "StarveW1|starve;1" "StarveW2|starve;2" "StarveW4|starve;4"
                "Independence|indep" "StaleArm|stale" "CloseReuse|reuse" "Stop|stop")
    string(REPLACE "|" ";" _pair "${_pair}")
    list(GET _pair 0 _name)
    list(SUBLIST _pair 1 -1 _args)
    add_test(NAME GoFiberOwnedPoll${_name}Test COMMAND gof_test_owned_poll ${_args})
    set_tests_properties(GoFiberOwnedPoll${_name}Test PROPERTIES TIMEOUT 60)
    if(_name STREQUAL "StarveW4")
      # This scenario occupies four busy worker threads while measuring a
      # per-readiness wall-time bound. Don't run another CTest workload on
      # the same runner (notably the owned-poll idle case's busy writer).
      set_tests_properties(GoFiberOwnedPoll${_name}Test PROPERTIES RUN_SERIAL TRUE)
    endif()
    if(COMMAND nostrc_describe_test)
      nostrc_describe_test(GoFiberOwnedPoll${_name}Test OWNER libgo TARGETS gof_test_owned_poll)
    endif()
  endforeach()
  # Stage 2 test (7): every GoFiberIo* suite again with GOF_POLL=worker.
  foreach(_case "IoTest|gof_test_io|1" "IoDeadlockTest|gof_test_io_deadlock|1"
                "IoTimeoutTest|gof_test_io_timeout|1" "IoTimeoutTestW4|gof_test_io_timeout|4"
                "IoDeadlockTestW4|gof_test_io_deadlock|4" "IoDatagramTest|gof_test_io_datagram|1"
                "IoDatagramTestW4|gof_test_io_datagram|4" "IoLoopbackTest|gof_test_io_loopback|1"
                "IoLoopbackTestW4|gof_test_io_loopback|4" "IoIdleTestW1|gof_test_io_idle|1"
                "IoIdleTestW4|gof_test_io_idle|4" "IoOwnedTest|gof_test_io_owned|1")
    string(REPLACE "|" ";" _case "${_case}")
    list(GET _case 0 _name)
    list(GET _case 1 _target)
    list(GET _case 2 _workers)
    add_test(NAME GoFiber${_name}PollWorker COMMAND ${_target})
    set_tests_properties(GoFiber${_name}PollWorker PROPERTIES TIMEOUT 60
      ENVIRONMENT "GOF_NWORKERS=${_workers};GOF_POLL=worker")
    if(COMMAND nostrc_describe_test)
      nostrc_describe_test(GoFiber${_name}PollWorker OWNER libgo TARGETS ${_target})
    endif()
  endforeach()
endif()

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
  nostrc_finalize_test_inventory()
endif()
