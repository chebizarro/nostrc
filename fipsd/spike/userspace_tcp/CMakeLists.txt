# Spike nostrc-28k61: fipsd's IPv6 shim driven by an in-process lwIP stack
# instead of a kernel TUN. Only built with -DFIPSD_ENABLE_USERSPACE_TCP_SPIKE=ON.
# lwIP is the vendored copy (third_party/lwip, fipsd/lwip/FipsdLwip.cmake),
# built again with port/lwipopts.h, which adds the spike's route hook (two
# nodes in one stack) to fipsd's configuration.
fipsd_add_lwip_library(fipsd_spike_lwip PORT_DIRS "${CMAKE_CURRENT_SOURCE_DIR}/port")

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
  add_test(NAME FipsdSpikeLwipSymbolPrefixTest
    COMMAND "${CMAKE_COMMAND}" "-DNM=${CMAKE_NM}" "-DARCHIVE=$<TARGET_FILE:fipsd_spike_lwip>"
      "-DPREFIX=${FIPSD_LWIP_PREFIX}" "-DSTRIP_UNDERSCORE=$<BOOL:${APPLE}>"
      "-DHEADER=${FIPSD_LWIP_PORT_DIR}/fipsd_lwip_symbols.h" -DMODE=check
      -P "${CMAKE_CURRENT_SOURCE_DIR}/../../lwip/symbols.cmake")
  set_tests_properties(FipsdSpikeLwipSymbolPrefixTest PROPERTIES LABELS "fips;spike;ipv6")
endif()
