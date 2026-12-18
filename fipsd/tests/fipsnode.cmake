# libfipsnode through its public header only (nostrc-n64iq.7/.8), against the
# shared library and against the static archive; shared by the POSIX suite
# (CMakeLists.txt) and the Windows subset (windows.cmake). The pair scenario
# spawns a second process of the same executable.
find_package(Threads REQUIRED)
foreach(_variant IN ITEMS shared static)
  set(_target fipsnode_${_variant}_test)
  add_executable(${_target} test_fipsnode.c)
  if(_variant STREQUAL "shared")
    target_link_libraries(${_target} PRIVATE fipsnode Threads::Threads)
  else()
    target_link_libraries(${_target} PRIVATE fipsnode_static Threads::Threads)
  endif()
  if(WIN32)
    target_link_libraries(${_target} PRIVATE ws2_32)
  endif()
  set_target_properties(${_target} PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED YES C_EXTENSIONS NO)
  apply_warnings(${_target})
  add_dependencies(fipsd_tests ${_target})
  string(TOUPPER "${_variant}" _upper)
  string(SUBSTRING "${_upper}" 0 1 _first)
  string(SUBSTRING "${_variant}" 1 -1 _rest)
  set(_name "FipsNode${_first}${_rest}")
  add_test(NAME ${_name}ApiTest COMMAND ${_target} api)
  add_test(NAME ${_name}PairTest COMMAND ${_target} pair)
  add_test(NAME ${_name}ConnectTest COMMAND ${_target} connect)
  add_test(NAME ${_name}StartStopTest COMMAND ${_target} startstop)
  set(_tests ${_name}ApiTest ${_name}PairTest ${_name}ConnectTest ${_name}StartStopTest)
  set_tests_properties(${_tests} PROPERTIES TIMEOUT 300 LABELS "fips;ipv6;node;ustack;fipsnode")
  if(WIN32 AND _variant STREQUAL "shared")
    # Windows has no RPATH: the loader finds libfipsnode.dll through PATH.
    set_tests_properties(${_tests} PROPERTIES
      ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:$<TARGET_FILE_DIR:fipsnode>")
  endif()
  foreach(_test IN LISTS _tests)
    nostrc_describe_test(${_test} OWNER fipsd TARGETS ${_target})
  endforeach()
endforeach()
# A static host with its own libgo and libnostr ahead of the archive and its
# own definition of an internal name: no duplicate symbols, no binding to the
# host's copies (nostrc-n64iq.16; MinGW renames the internals).
add_executable(fipsnode_static_host_test test_fipsnode_host.c)
target_link_libraries(fipsnode_static_host_test PRIVATE nostrgo nostr fipsnode_static Threads::Threads)
if(WIN32)
  target_link_libraries(fipsnode_static_host_test PRIVATE ws2_32)
endif()
set_target_properties(fipsnode_static_host_test PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED YES C_EXTENSIONS NO)
apply_warnings(fipsnode_static_host_test)
add_dependencies(fipsd_tests fipsnode_static_host_test)
add_test(NAME FipsNodeStaticHostTest COMMAND fipsnode_static_host_test)
set_tests_properties(FipsNodeStaticHostTest PROPERTIES TIMEOUT 300 LABELS "fips;ipv6;node;ustack;fipsnode")
nostrc_describe_test(FipsNodeStaticHostTest OWNER fipsd TARGETS fipsnode_static_host_test)

# The example program (fipsd/examples/fipsnode, nostrc-n64iq.9) and the n64iq
# acceptance: two unprivileged processes, each embedding a node, exchange data
# both ways. The example waits in poll() (select() on Windows) and the driver
# spawns with posix_spawn (CreateProcess); on Windows too since nostrc-n64iq.18.
#   FipsNodeExampleTest              the example built in-tree against fipsnode
#   FipsNodeOutOfTree{Shared,Static}Test
#                                    install only the fipsnode component into a
#                                    scratch prefix, build the example as its own
#                                    project through pkg-config, run the pair
#   FipsNodeNetnsInteropTest         (opt-in, privileged, Linux; nostrc-n64iq.10)
#                                    kernel TCP through a TUN-mode fipsd in a
#                                    throwaway netns <-> the example, unprivileged
set(_fipsnode_example_dir "${CMAKE_CURRENT_LIST_DIR}/../examples/fipsnode")
add_executable(fipsnode_exchange "${_fipsnode_example_dir}/exchange.c")
set_target_properties(fipsnode_exchange PROPERTIES OUTPUT_NAME fipsnode-exchange
  C_STANDARD 11 C_STANDARD_REQUIRED YES C_EXTENSIONS NO)
target_link_libraries(fipsnode_exchange PRIVATE fipsnode)
add_executable(fipsnode_two_process fipsnode_two_process.c)
set_target_properties(fipsnode_two_process PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED YES C_EXTENSIONS NO)
foreach(_target fipsnode_exchange fipsnode_two_process)
  apply_warnings(${_target})
  if(WIN32)
    target_link_libraries(${_target} PRIVATE ws2_32)
  endif()
endforeach()
# The out-of-tree tests install what fipsnode and the static archive build.
add_dependencies(fipsd_tests fipsnode_exchange fipsnode_two_process fipsnode fipsnode_static)

add_test(NAME FipsNodeExampleTest COMMAND fipsnode_two_process $<TARGET_FILE:fipsnode_exchange>)
set(_fipsnode_example_tests FipsNodeExampleTest)

# The consumer is compiled as the tree is: same compiler, same sanitizers
# (an instrumented library needs an instrumented link).
set(_fipsnode_san "")
if(GO_ENABLE_TSAN)
  list(APPEND _fipsnode_san -fsanitize=thread)
endif()
if(GO_ENABLE_ASAN)
  list(APPEND _fipsnode_san -fsanitize=address)
endif()
if(GO_ENABLE_UBSAN)
  list(APPEND _fipsnode_san -fsanitize=undefined)
endif()
list(JOIN _fipsnode_san " " _fipsnode_san)
foreach(_variant IN ITEMS shared static)
  string(SUBSTRING "${_variant}" 0 1 _first)
  string(TOUPPER "${_first}" _first)
  string(SUBSTRING "${_variant}" 1 -1 _rest)
  set(_name FipsNodeOutOfTree${_first}${_rest}Test)
  add_test(NAME ${_name} COMMAND "${CMAKE_COMMAND}"
    "-DVARIANT=${_variant}" "-DFIPSD_BINARY_DIR=${PROJECT_BINARY_DIR}" "-DLIBDIR=${CMAKE_INSTALL_LIBDIR}"
    "-DEXAMPLE_DIR=${_fipsnode_example_dir}" "-DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/fipsnode-oot-${_variant}"
    "-DDRIVER=$<TARGET_FILE:fipsnode_two_process>" "-DGENERATOR=${CMAKE_GENERATOR}"
    "-DMAKE_PROGRAM=${CMAKE_MAKE_PROGRAM}" "-DC_COMPILER=${CMAKE_C_COMPILER}"
    "-DC_FLAGS=${_fipsnode_san}" "-DLINK_FLAGS=${_fipsnode_san}" "-DEXE_SUFFIX=${CMAKE_EXECUTABLE_SUFFIX}"
    -P "${CMAKE_CURRENT_LIST_DIR}/fipsnode_out_of_tree.cmake")
  list(APPEND _fipsnode_example_tests ${_name})
endforeach()
set_tests_properties(${_fipsnode_example_tests} PROPERTIES TIMEOUT 600 LABELS "fips;ipv6;node;ustack;fipsnode")
if(WIN32)
  # The in-tree example links the DLL; the out-of-tree tests put their own
  # prefix's bin/ on PATH.
  set_tests_properties(FipsNodeExampleTest PROPERTIES
    ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:$<TARGET_FILE_DIR:fipsnode>")
endif()
nostrc_describe_test(FipsNodeExampleTest OWNER fipsd TARGETS fipsnode_exchange fipsnode_two_process)
foreach(_name IN ITEMS FipsNodeOutOfTreeSharedTest FipsNodeOutOfTreeStaticTest)
  nostrc_describe_test(${_name} OWNER fipsd TARGETS fipsnode fipsnode_static fipsnode_two_process)
endforeach()

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  option(FIPSD_ENABLE_PRIVILEGED_TESTS
    "Register tests that need root (sudo -n): network namespaces and TUN devices" OFF)
  if(FIPSD_ENABLE_PRIVILEGED_TESTS)
    find_package(Python3 3.9 REQUIRED COMPONENTS Interpreter)
    add_test(NAME FipsNodeNetnsInteropTest COMMAND "${Python3_EXECUTABLE}" -I
      "${CMAKE_CURRENT_LIST_DIR}/fipsnode_netns_interop.py" $<TARGET_FILE:fipsd> $<TARGET_FILE:fipsnode_exchange>)
    # 77: no root and no passwordless sudo, or no netns/TUN support.
    set_tests_properties(FipsNodeNetnsInteropTest PROPERTIES TIMEOUT 600 SKIP_RETURN_CODE 77
      LABELS "fips;ipv6;node;ustack;fipsnode;tun;privileged")
    nostrc_describe_test(FipsNodeNetnsInteropTest OWNER fipsd TARGETS fipsd fipsnode_exchange)
  endif()
endif()

# Runtime peers over the Nostr rendezvous (nostrc-5ectc): three processes,
# configured_only, no peers in YAML, the in-process relay fixture and a
# loopback STUN responder; against the shared library and the static archive.
# fipsd_lib is linked for the relay fixture alone (libnostr, libgo); the
# test itself uses only fips/node.h, and libfipsnode's own copies stay hidden.
if(TARGET PkgConfig::FIPSD_RELAY_TEST)
  foreach(_variant IN ITEMS shared static)
    set(_target fipsnode_rendezvous_${_variant}_test)
    add_executable(${_target} test_fipsnode_rendezvous.c nostr_relay_fixture.c)
    if(_variant STREQUAL "shared")
      target_link_libraries(${_target} PRIVATE fipsnode)
    else()
      target_link_libraries(${_target} PRIVATE fipsnode_static)
    endif()
    target_link_libraries(${_target} PRIVATE fipsd_lib PkgConfig::FIPSD_RELAY_TEST Threads::Threads)
    set_target_properties(${_target} PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED YES C_EXTENSIONS NO)
    apply_warnings(${_target})
    add_dependencies(fipsd_tests ${_target})
    string(SUBSTRING "${_variant}" 0 1 _first)
    string(TOUPPER "${_first}" _first)
    string(SUBSTRING "${_variant}" 1 -1 _rest)
    set(_name FipsNode${_first}${_rest}RendezvousTest)
    add_test(NAME ${_name} COMMAND ${_target})
    set_tests_properties(${_name} PROPERTIES TIMEOUT 300 LABELS "fips;nostr;relay;traversal;node;fipsnode")
    nostrc_describe_test(${_name} OWNER fipsd TARGETS ${_target})
  endforeach()
endif()

# fips_node_stop() during fips_node_start() (nostrc-w66or): libfipsnode's
# sources compiled again with their test seams (FIPSNODE_TEST_SEAMS), which
# hold the start after pthread_create() while a second thread stops.
add_executable(fipsnode_start_stop_test test_fipsnode_start_stop.c
  ../src/embed/node.c ../src/embed/status.c ../src/embed/stream.c ../src/embed/wake.c)
target_compile_definitions(fipsnode_start_stop_test PRIVATE FIPSNODE_TEST_SEAMS FIPS_NODE_STATIC)
target_include_directories(fipsnode_start_stop_test PRIVATE
  "${CMAKE_CURRENT_LIST_DIR}/../include" "${CMAKE_CURRENT_LIST_DIR}/../src"
  "$<TARGET_PROPERTY:fipsnode_objects,INCLUDE_DIRECTORIES>")
target_link_libraries(fipsnode_start_stop_test PRIVATE fipsd_lib Threads::Threads)
if(WIN32)
  target_link_libraries(fipsnode_start_stop_test PRIVATE ws2_32)
endif()
set_target_properties(fipsnode_start_stop_test PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED YES C_EXTENSIONS NO)
apply_warnings(fipsnode_start_stop_test)
add_dependencies(fipsd_tests fipsnode_start_stop_test)
add_test(NAME FipsNodeStartStopRaceTest COMMAND fipsnode_start_stop_test)
set_tests_properties(FipsNodeStartStopRaceTest PROPERTIES TIMEOUT 300 LABELS "fips;node;fipsnode")
nostrc_describe_test(FipsNodeStartStopRaceTest OWNER fipsd TARGETS fipsnode_start_stop_test)

# Production browser and public event/snapshot path, with in-memory I/O.
if(NOT WIN32)
  add_executable(fipsnode_lan_test test_fipsnode_lan.c
    ../src/embed/node.c ../src/embed/status.c ../src/embed/stream.c ../src/embed/wake.c)
  target_compile_definitions(fipsnode_lan_test PRIVATE FIPSNODE_TEST_SEAMS FIPS_NODE_STATIC)
  target_include_directories(fipsnode_lan_test PRIVATE
    "${CMAKE_CURRENT_LIST_DIR}/../include" "${CMAKE_CURRENT_LIST_DIR}/../src"
    "$<TARGET_PROPERTY:fipsnode_objects,INCLUDE_DIRECTORIES>")
  target_link_libraries(fipsnode_lan_test PRIVATE fipsd_lib Threads::Threads)
  set_target_properties(fipsnode_lan_test PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED YES C_EXTENSIONS NO)
  target_compile_options(fipsnode_lan_test PRIVATE -UNDEBUG)
  apply_warnings(fipsnode_lan_test)
  add_dependencies(fipsd_tests fipsnode_lan_test)
  add_test(NAME FipsNodeLanSnapshotTest COMMAND fipsnode_lan_test)
  set_tests_properties(FipsNodeLanSnapshotTest PROPERTIES TIMEOUT 30 LABELS "fips;node;fipsnode;mdns")
  nostrc_describe_test(FipsNodeLanSnapshotTest OWNER fipsd TARGETS fipsnode_lan_test)
endif()
