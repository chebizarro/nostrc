include("${CMAKE_CURRENT_LIST_DIR}/../../cmake/NostrcVisibility.cmake")


project(nip46)

if(NOT COMMAND declare_component_version)
  include("${CMAKE_CURRENT_LIST_DIR}/../../cmake/VersionHelpers.cmake")
endif()
# One version for the NIP-46 core and optional GLib client/bunker layer.
declare_component_version(nip46 0 3 1)

set(NIP46_INC ${CMAKE_CURRENT_SOURCE_DIR}/include)

set(NIP46_CORE_SRC
  ${CMAKE_CURRENT_SOURCE_DIR}/src/core/nip46_session.c
  ${CMAKE_CURRENT_SOURCE_DIR}/src/core/nip46_uri.c
  ${CMAKE_CURRENT_SOURCE_DIR}/src/core/nip46_envelope.c
  ${CMAKE_CURRENT_SOURCE_DIR}/src/core/nip46_msg.c
)

add_library(nostr_nip46_core STATIC ${NIP46_CORE_SRC})
nostrc_library_visibility(nostr_nip46_core NOSTR_NIP46_API
  nostr/nip46/export.h "${CMAKE_INSTALL_INCLUDEDIR}/nostr/nip46")
target_include_directories(nostr_nip46_core PUBLIC ${NIP46_INC})
# Ensure nip44/nip04 headers are visible and libraries linked
target_include_directories(nostr_nip46_core PUBLIC
  ${CMAKE_SOURCE_DIR}/nips/nip04/include
  ${CMAKE_SOURCE_DIR}/nips/nip44/include)
target_link_libraries(nostr_nip46_core PUBLIC nostr nip04 nostr_nip44_core nostr_json)
if(WIN32)
  target_link_libraries(nostr_nip46_core PRIVATE ws2_32)
endif()

add_executable(test_nip46_fips_links tests/test_fips_links.c)
target_link_libraries(test_nip46_fips_links PRIVATE nostr_nip46_core)
add_test(NAME test_nip46_fips_links COMMAND test_nip46_fips_links
  "${CMAKE_CURRENT_SOURCE_DIR}/tests/vectors/fips-links.json")

add_executable(test_nip46_exchange tests/test_exchange.c)
target_link_libraries(test_nip46_exchange PRIVATE nostr_nip46_core)
add_test(NAME test_nip46_exchange COMMAND test_nip46_exchange)
set_tests_properties(test_nip46_exchange PROPERTIES TIMEOUT 20)

# Optional GLib layer if nostr_glib is available
set(NIP46_GLIB_SRC
  ${CMAKE_CURRENT_SOURCE_DIR}/src/glib/nip46_client_g.c
  ${CMAKE_CURRENT_SOURCE_DIR}/src/glib/nip46_bunker_g.c
)
# B11/D-14: gated on NOSTR_WITH_GLIB so headless builds don't require GIO.
if (NOSTR_WITH_GLIB AND EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/src/glib/nip46_client_g.c)
  find_package(PkgConfig REQUIRED)
  pkg_check_modules(GIO REQUIRED gio-2.0)
  add_library(nostr_nip46_glib ${NIP46_GLIB_SRC})
  nostrc_library_visibility(nostr_nip46_glib NOSTR_NIP46_GLIB_API
    nostr/nip46/glib-export.h "${CMAKE_INSTALL_INCLUDEDIR}/nostr/nip46")
  target_include_directories(nostr_nip46_glib PUBLIC ${NIP46_INC} ${GIO_INCLUDE_DIRS})
  target_link_directories(nostr_nip46_glib PUBLIC ${GIO_LIBRARY_DIRS})
  target_link_libraries(nostr_nip46_glib PUBLIC nostr_nip46_core ${GIO_LIBRARIES})
endif()

# Deallocation-boundary checks compile the production message implementation
# with allocator observers, so no freed-memory reads or public hooks are needed.
add_executable(test_nip46_msg_wipe tests/test_msg_wipe.c)
target_link_libraries(test_nip46_msg_wipe PRIVATE nostr_nip46_core)
add_test(NAME test_nip46_msg_wipe COMMAND test_nip46_msg_wipe)

# Caller ownership and GLib lifetime regressions.
add_executable(test_nip46_pending_lifetime tests/test_pending_lifetime.c)
target_link_libraries(test_nip46_pending_lifetime PRIVATE nostr_nip46_core)
add_test(NAME test_nip46_pending_lifetime COMMAND test_nip46_pending_lifetime)
set_tests_properties(test_nip46_pending_lifetime PROPERTIES TIMEOUT 60)
add_executable(test_nip46_caller_hardening tests/test_caller_hardening.c)
target_link_libraries(test_nip46_caller_hardening PRIVATE nostr_nip46_core)
add_test(NAME test_nip46_caller_hardening COMMAND test_nip46_caller_hardening)
if(TARGET nostr_nip46_glib)
  add_executable(test_nip46_glib_lifetime tests/test_glib_lifetime.c)
  target_link_libraries(test_nip46_glib_lifetime PRIVATE nostr_nip46_glib)
  add_test(NAME test_nip46_glib_lifetime COMMAND test_nip46_glib_lifetime)
endif()


# C1 hardening consolidation (nostrc-ot2c.2)
if (EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_nip46_c1_hardening.c)
  add_executable(test_nip46_c1_hardening tests/test_nip46_c1_hardening.c)
  target_link_libraries(test_nip46_c1_hardening PRIVATE nostr_nip46_core)
  add_test(NAME test_nip46_c1_hardening COMMAND test_nip46_c1_hardening)
  set_tests_properties(test_nip46_c1_hardening PROPERTIES TIMEOUT 60)
endif()

# C2 per-request lifecycle (nostrc-ot2c.3)
if (EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_nip46_request_lifecycle.c)
  add_executable(test_nip46_request_lifecycle tests/test_nip46_request_lifecycle.c)
  target_link_libraries(test_nip46_request_lifecycle PRIVATE nostr_nip46_core)
  add_test(NAME test_nip46_request_lifecycle COMMAND test_nip46_request_lifecycle)
  set_tests_properties(test_nip46_request_lifecycle PROPERTIES TIMEOUT 60)
endif()

# C3 relay lifecycle (nostrc-ot2c.4)
if (EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_nip46_relay_lifecycle.c)
  add_executable(test_nip46_relay_lifecycle tests/test_nip46_relay_lifecycle.c)
  target_link_libraries(test_nip46_relay_lifecycle PRIVATE nostr_nip46_core)
  add_test(NAME test_nip46_relay_lifecycle COMMAND test_nip46_relay_lifecycle)
  set_tests_properties(test_nip46_relay_lifecycle PROPERTIES TIMEOUT 60)
endif()

# C4 signed response admission (nostrc-ot2c.5)
if (EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_nip46_signed_response_admission.c)
  add_executable(test_nip46_signed_response_admission tests/test_nip46_signed_response_admission.c)
  target_link_libraries(test_nip46_signed_response_admission PRIVATE nostr_nip46_core)
  add_test(NAME test_nip46_signed_response_admission COMMAND test_nip46_signed_response_admission)
  set_tests_properties(test_nip46_signed_response_admission PROPERTIES TIMEOUT 60)
endif()

# Tests
if (EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_uri.c)
  add_executable(test_nip46_uri tests/test_uri.c)
  target_link_libraries(test_nip46_uri PRIVATE nostr_nip46_core)
  add_test(NAME test_nip46_uri COMMAND test_nip46_uri)
endif()

if (EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_envelope_build.c)
  add_executable(test_nip46_envelope_build tests/test_envelope_build.c)
  target_link_libraries(test_nip46_envelope_build PRIVATE nostr_nip46_core)
  add_test(NAME test_nip46_envelope_build COMMAND test_nip46_envelope_build)
endif()

if (EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_msg.c)
  add_executable(test_nip46_msg tests/test_msg.c)
  target_link_libraries(test_nip46_msg PRIVATE nostr_nip46_core)
  add_test(NAME test_nip46_msg COMMAND test_nip46_msg)
endif()

if (EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_bunker_uri_issue.c)
  add_executable(test_nip46_bunker_uri_issue tests/test_bunker_uri_issue.c)
  target_link_libraries(test_nip46_bunker_uri_issue PRIVATE nostr_nip46_core)
  add_test(NAME test_nip46_bunker_uri_issue COMMAND test_nip46_bunker_uri_issue)
endif()

if (EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_client_connect.c)
  add_executable(test_nip46_client_connect tests/test_client_connect.c)
  target_link_libraries(test_nip46_client_connect PRIVATE nostr_nip46_core)
  add_test(NAME test_nip46_client_connect COMMAND test_nip46_client_connect)
endif()

if (EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_client_connect_edge.c)
  add_executable(test_nip46_client_connect_edge tests/test_client_connect_edge.c)
  target_link_libraries(test_nip46_client_connect_edge PRIVATE nostr_nip46_core)
  add_test(NAME test_nip46_client_connect_edge COMMAND test_nip46_client_connect_edge)
endif()

if (EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_bunker_reply.c)
  add_executable(test_nip46_bunker_reply tests/test_bunker_reply.c)
  target_link_libraries(test_nip46_bunker_reply PRIVATE nostr_nip46_core)
  add_test(NAME test_nip46_bunker_reply COMMAND test_nip46_bunker_reply)
endif()

if (EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_client_api.c)
  add_executable(test_nip46_client_api tests/test_client_api.c)
  target_link_libraries(test_nip46_client_api PRIVATE nostr_nip46_core)
  add_test(NAME test_nip46_client_api COMMAND test_nip46_client_api)
endif()

if (EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_bunker_roundtrip.c)
  add_executable(test_nip46_bunker_roundtrip tests/test_bunker_roundtrip.c)
  target_link_libraries(test_nip46_bunker_roundtrip PRIVATE nostr_nip46_core)
  add_test(NAME test_nip46_bunker_roundtrip COMMAND test_nip46_bunker_roundtrip)
endif()

if (EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_bunker_connect_auth.c)
  add_executable(test_nip46_bunker_connect_auth tests/test_bunker_connect_auth.c)
  target_link_libraries(test_nip46_bunker_connect_auth PRIVATE nostr_nip46_core)
  add_test(NAME test_nip46_bunker_connect_auth COMMAND test_nip46_bunker_connect_auth)
endif()

# Bead nostrc-pvha: bunker's default handler for nip44_encrypt /
# nip44_decrypt, the wire the broker's portable-home wrap-key hand-off
# runs on.
if (EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_bunker_nip44.c)
  add_executable(test_nip46_bunker_nip44 tests/test_bunker_nip44.c)
  target_link_libraries(test_nip46_bunker_nip44 PRIVATE nostr_nip46_core)
  add_test(NAME test_nip46_bunker_nip44 COMMAND test_nip46_bunker_nip44)
endif()

if (EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_bunker_sign_event_cb.c)
  add_executable(test_nip46_bunker_sign_event_cb tests/test_bunker_sign_event_cb.c)
  target_link_libraries(test_nip46_bunker_sign_event_cb PRIVATE nostr_nip46_core)
  add_test(NAME test_nip46_bunker_sign_event_cb COMMAND test_nip46_bunker_sign_event_cb)
endif()

if (EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_bunker_sign_event_real.c)
  add_executable(test_nip46_bunker_sign_event_real tests/test_bunker_sign_event_real.c)
  target_link_libraries(test_nip46_bunker_sign_event_real PRIVATE nostr_nip46_core)
  add_test(NAME test_nip46_bunker_sign_event_real COMMAND test_nip46_bunker_sign_event_real)
endif()

if (EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_bunker_sign_event_acl_deny.c)
  add_executable(test_nip46_bunker_sign_event_acl_deny tests/test_bunker_sign_event_acl_deny.c)
  target_link_libraries(test_nip46_bunker_sign_event_acl_deny PRIVATE nostr_nip46_core)
  add_test(NAME test_nip46_bunker_sign_event_acl_deny COMMAND test_nip46_bunker_sign_event_acl_deny)
endif()

# Comprehensive test suite (new)
if (EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_uri_comprehensive.c)
  add_executable(test_nip46_uri_comprehensive tests/test_uri_comprehensive.c)
  target_link_libraries(test_nip46_uri_comprehensive PRIVATE nostr_nip46_core)
  add_test(NAME test_nip46_uri_comprehensive COMMAND test_nip46_uri_comprehensive)
endif()

if (EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_session_management.c)
  add_executable(test_nip46_session_management tests/test_session_management.c)
  target_link_libraries(test_nip46_session_management PRIVATE nostr_nip46_core)
  add_test(NAME test_nip46_session_management COMMAND test_nip46_session_management)
endif()

if (EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_msg_comprehensive.c)
  add_executable(test_nip46_msg_comprehensive tests/test_msg_comprehensive.c)
  target_link_libraries(test_nip46_msg_comprehensive PRIVATE nostr_nip46_core)
  add_test(NAME test_nip46_msg_comprehensive COMMAND test_nip46_msg_comprehensive)
endif()

if (EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_encryption_detection.c)
  add_executable(test_nip46_encryption_detection tests/test_encryption_detection.c)
  target_link_libraries(test_nip46_encryption_detection PRIVATE nostr_nip46_core)
  add_test(NAME test_nip46_encryption_detection COMMAND test_nip46_encryption_detection)
endif()

add_executable(test_nip46_transport_modes tests/test_transport_modes.c)
target_link_libraries(test_nip46_transport_modes PRIVATE nostr_nip46_core)
add_test(NAME test_nip46_transport_modes COMMAND test_nip46_transport_modes)

if (EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_async_api.c)
  add_executable(test_nip46_async_api tests/test_async_api.c)
  target_link_libraries(test_nip46_async_api PRIVATE nostr_nip46_core)
  add_test(NAME test_nip46_async_api COMMAND test_nip46_async_api)
endif()

if (EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_rpc_flow_mock.c)
  add_executable(test_nip46_rpc_flow_mock tests/test_rpc_flow_mock.c)
  target_link_libraries(test_nip46_rpc_flow_mock PRIVATE nostr_nip46_core)
  add_test(NAME test_nip46_rpc_flow_mock COMMAND test_nip46_rpc_flow_mock)
endif()

if (EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_response_validation.c)
  add_executable(test_nip46_response_validation tests/test_response_validation.c)
  target_link_libraries(test_nip46_response_validation PRIVATE nostr_nip46_core)
  add_test(NAME test_nip46_response_validation COMMAND test_nip46_response_validation)
endif()

# nostrc-z1fb Phase 1: nostrconnect:// client-initiated QR login library tests
if (EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_nostrconnect_qr_login.c)
  add_executable(test_nip46_nostrconnect_qr_login tests/test_nostrconnect_qr_login.c)
  target_link_libraries(test_nip46_nostrconnect_qr_login PRIVATE nostr_nip46_core)
  add_test(NAME test_nip46_nostrconnect_qr_login COMMAND test_nip46_nostrconnect_qr_login)
  set_tests_properties(test_nip46_nostrconnect_qr_login PROPERTIES TIMEOUT 60)
endif()

# Mocked E2E tests for sign-in flows
if (EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_nip46_e2e_mock.c)
  add_executable(test_nip46_e2e_mock tests/test_nip46_e2e_mock.c)
  target_link_libraries(test_nip46_e2e_mock PRIVATE nostr_nip46_core)
  add_test(NAME test_nip46_e2e_mock COMMAND test_nip46_e2e_mock)
endif()

# Examples
if (EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/examples/nostr-nip46-client.c)
  add_executable(nostr-nip46-client examples/nostr-nip46-client.c)
  target_link_libraries(nostr-nip46-client PRIVATE nostr_nip46_core)
endif()
if (EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/examples/nostr-nip46-bunker.c)
  add_executable(nostr-nip46-bunker examples/nostr-nip46-bunker.c)
  target_link_libraries(nostr-nip46-bunker PRIVATE nostr_nip46_core)
endif()

# Install headers
install(DIRECTORY ${NIP46_INC}/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
  FILES_MATCHING PATTERN "*.h" PATTERN "*_g.h" EXCLUDE PATTERN "nip46_fips.h" EXCLUDE)

include("${CMAKE_CURRENT_LIST_DIR}/../../cmake/NostrcNipPackage.cmake")
nostrc_install_nip(nostr_nip46_core nip46 "nostr >= 2.5.2" "nip04 >= 0.1.1 nip44 >= 0.1.1 libnostr-json >= 2.0.2")
if(TARGET nostr_nip46_glib)
  set(nip46-glib_VERSION "$CACHE{nip46_VERSION}")
  set(nip46-glib_VERSION_HEADER "${nip46_VERSION_HEADER}")
  set(nip46-glib_VERSION_HEADER_DIR "${nip46_VERSION_HEADER_DIR}")
  nostrc_install_nip(nostr_nip46_glib nip46-glib "nip46 >= 0.3.0" "" EXTERNAL_PUBLIC gio-2.0)
  install(FILES ${NIP46_INC}/nostr/nip46/nip46_client_g.h DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/nostr/nip46)
endif()

include("${CMAKE_CURRENT_LIST_DIR}/../../cmake/NostrcCTestJsonDll.cmake")

if(BUILD_TESTING AND UNIX)
  find_package(Python3 REQUIRED COMPONENTS Interpreter)
  add_executable(test_nip46_identity_diagnostic tests/test_identity_diagnostic.c)
  target_link_libraries(test_nip46_identity_diagnostic PRIVATE nostr_nip46_core)
  add_test(NAME test_nip46_identity_diagnostic
    COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/../../libnostr/tests/relay_handshake_fixture.py"
            $<TARGET_FILE:test_nip46_identity_diagnostic> --nip46)
  set_tests_properties(test_nip46_identity_diagnostic PROPERTIES TIMEOUT 40 LABELS "nip46;integration")
  if(COMMAND nostrc_describe_test)
    nostrc_describe_test(test_nip46_identity_diagnostic OWNER nip46 TARGETS test_nip46_identity_diagnostic)
  endif()
endif()

include(cmake/Nip46Fips.cmake)
