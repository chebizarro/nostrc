# lwIP 2.2.1 (BSD-3-Clause), vendored under third_party/lwip, as the
# userspace TCP/IP stack for the embedded FIPS node (nostrc-n64iq.2; design
# docs/designs/fips-embedded-ipv6-spike-2026-12-11.md). Carry the marked fipsd
# changes forward when updating lwIP: the zero-length window test in tcp_in.c
# (nostrc-0fqh4), the timer start after accepted output in tcp_out.c, and the
# delayed ACK retry in tcp.c (nostrc-h3n5u.2). The port lives next to this file:
#   port/fipsd_lwipopts.h    IPv6 + TCP only, raw API, NO_SYS=1
#   port/arch/cc.h           compiler/platform glue
#   port/fipsd_lwip_port.c   sys_now() and the random source lwIP asks its host for
#   port/fipsd_lwip_prefix.h every external lwIP symbol renamed fipsd_lwip_*, so
#                            the archive links next to fipsd_lib (its own tcp_*
#                            names) and inside host programs
#   port/fipsd_lwip_hooks.h  the hooks: source-address route, ISNs, TCP in/out
# Linked into fipsd_lib for the userspace TCP stack (src/ustack); only its
# stack.c includes lwIP headers. FipsdLwipSymbolPrefixTest fails when an lwIP
# global escapes the prefix. To regenerate the list after an lwIP update:
#   cmake --build <build> --target fipsd_lwip_symbols
include_guard(GLOBAL)
get_filename_component(FIPSD_LWIP_DIR "${CMAKE_CURRENT_LIST_DIR}/../../third_party/lwip" ABSOLUTE)
set(FIPSD_LWIP_PORT_DIR "${CMAKE_CURRENT_LIST_DIR}/port")
set(FIPSD_LWIP_PREFIX fipsd_lwip_)
# Upstream's core and IPv6 file lists (src/Filelists.cmake, not vendored: it
# writes into the source tree and defines its own targets). Files whose feature
# is off in fipsd_lwipopts.h compile to nothing.
set(FIPSD_LWIP_SOURCES "${FIPSD_LWIP_PORT_DIR}/fipsd_lwip_port.c")
foreach(_src init def dns inet_chksum ip mem memp netif pbuf raw stats sys
    altcp altcp_alloc altcp_tcp tcp tcp_in tcp_out timeouts udp
    ipv6/dhcp6 ipv6/ethip6 ipv6/icmp6 ipv6/inet6 ipv6/ip6 ipv6/ip6_addr
    ipv6/ip6_frag ipv6/mld6 ipv6/nd6)
  list(APPEND FIPSD_LWIP_SOURCES "${FIPSD_LWIP_DIR}/src/core/${_src}.c")
endforeach()

# fipsd_add_lwip_library(<name> [PORT_DIRS <dir>...]): one lwIP archive built
# from the vendored sources. PORT_DIRS precede fipsd's port directory, so a
# variant can supply its own lwipopts.h on top of fipsd_lwipopts.h.
function(fipsd_add_lwip_library name)
  cmake_parse_arguments(PARSE_ARGV 1 ARG "" "" "PORT_DIRS")
  add_library(${name} STATIC ${FIPSD_LWIP_SOURCES})
  target_include_directories(${name} SYSTEM PUBLIC
    ${ARG_PORT_DIRS} "${FIPSD_LWIP_PORT_DIR}" "${FIPSD_LWIP_DIR}/src/include")
  set_target_properties(${name} PROPERTIES
    C_STANDARD 11 C_EXTENSIONS YES POSITION_INDEPENDENT_CODE ON)
  # Upstream code, built with its own defaults rather than nostrc's warning set.
  # ip_data has a tentative definition; emit it in BSS so archive indexes
  # and relocatable links can find the defining member.
  target_compile_options(${name} PRIVATE -w -fno-common)
  target_link_libraries(${name} PRIVATE PkgConfig::FIPSD_SODIUM)
endfunction()

fipsd_add_lwip_library(fipsd_lwip)

set(_fipsd_lwip_symbols_args
  "-DNM=${CMAKE_NM}" "-DARCHIVE=$<TARGET_FILE:fipsd_lwip>" "-DPREFIX=${FIPSD_LWIP_PREFIX}"
  "-DSTRIP_UNDERSCORE=$<BOOL:${APPLE}>"
  "-DHEADER=${FIPSD_LWIP_PORT_DIR}/fipsd_lwip_symbols.h")
add_custom_target(fipsd_lwip_symbols
  COMMAND "${CMAKE_COMMAND}" ${_fipsd_lwip_symbols_args} -DMODE=generate
    -P "${CMAKE_CURRENT_LIST_DIR}/symbols.cmake"
  DEPENDS fipsd_lwip
  COMMENT "fipsd: regenerating the lwIP symbol prefix list"
  VERBATIM)
if(BUILD_TESTING)
  # The test reads the archive, and CI builds fipsd_tests rather than all.
  if(TARGET fipsd_tests)
    add_dependencies(fipsd_tests fipsd_lwip)
  endif()
  add_test(NAME FipsdLwipSymbolPrefixTest
    COMMAND "${CMAKE_COMMAND}" ${_fipsd_lwip_symbols_args} -DMODE=check
      -P "${CMAKE_CURRENT_LIST_DIR}/symbols.cmake")
  set_tests_properties(FipsdLwipSymbolPrefixTest PROPERTIES LABELS "fips;ipv6")
endif()
