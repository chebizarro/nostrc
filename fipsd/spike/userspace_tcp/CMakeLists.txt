# Spike nostrc-28k61: fipsd's IPv6 shim driven by an in-process lwIP stack
# instead of a kernel TUN. Only built with -DFIPSD_ENABLE_USERSPACE_TCP_SPIKE=ON.
# lwIP (BSD-3-Clause) is fetched at a pinned commit; point
# FETCHCONTENT_SOURCE_DIR_FIPSD_SPIKE_LWIP at a local checkout to build offline.
include(FetchContent)
FetchContent_Declare(fipsd_spike_lwip
  GIT_REPOSITORY https://github.com/lwip-tcpip/lwip.git
  GIT_TAG 77dcd25a72509eb83f72b033d219b1d40cd8eb95 # STABLE-2_2_1_RELEASE
  SOURCE_SUBDIR _populate_only)
FetchContent_MakeAvailable(fipsd_spike_lwip)
set(LWIP_DIR "${fipsd_spike_lwip_SOURCE_DIR}")
include("${LWIP_DIR}/src/Filelists.cmake")

add_library(fipsd_spike_lwip STATIC ${lwipcore_SRCS} ${lwipcore6_SRCS})
target_include_directories(fipsd_spike_lwip SYSTEM PUBLIC
  "${CMAKE_CURRENT_SOURCE_DIR}/port" "${LWIP_DIR}/src/include")
# Third-party code: built with its own defaults, not nostrc's warning set.
set_target_properties(fipsd_spike_lwip PROPERTIES C_STANDARD 11 C_EXTENSIONS YES)
target_compile_options(fipsd_spike_lwip PRIVATE -w)
# lwIP exports ~236 unprefixed globals; fipsd_lib already defines tcp_bind
# (transport/tcp). Renamed here for the spike; production needs a prefixed
# lwIP build (see the findings doc).
target_compile_definitions(fipsd_spike_lwip PUBLIC tcp_bind=fipsd_lwip_tcp_bind)
apply_sanitizers(fipsd_spike_lwip)

add_executable(fipsd_spike_userspace_tcp spike_two_nodes.c ustack.c)
target_link_libraries(fipsd_spike_userspace_tcp PRIVATE fipsd_lib fipsd_spike_lwip)
set_target_properties(fipsd_spike_userspace_tcp PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED YES C_EXTENSIONS NO)
apply_warnings(fipsd_spike_userspace_tcp)
apply_sanitizers(fipsd_spike_userspace_tcp)
add_executable(fipsd_spike_userspace_peer spike_peer.c ustack.c)
target_link_libraries(fipsd_spike_userspace_peer PRIVATE fipsd_lib fipsd_spike_lwip)
set_target_properties(fipsd_spike_userspace_peer PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED YES C_EXTENSIONS NO)
apply_warnings(fipsd_spike_userspace_peer)
apply_sanitizers(fipsd_spike_userspace_peer)
if(BUILD_TESTING)
  add_test(NAME FipsdSpikeUserspaceTcpTest COMMAND fipsd_spike_userspace_tcp)
  set_tests_properties(FipsdSpikeUserspaceTcpTest PROPERTIES TIMEOUT 300 LABELS "fips;spike;ipv6" ENVIRONMENT "FIPSD_WORKERS=2")
endif()
