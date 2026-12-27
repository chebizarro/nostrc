include("${CMAKE_CURRENT_LIST_DIR}/../../cmake/NostrcVisibility.cmake")
include("${CMAKE_CURRENT_LIST_DIR}/../../cmake/VersionHelpers.cmake")

project(nip82)

# Same protocol-only layering as nipb0, but install a linkable library with
# a SONAME for the shared libnostr-nips0 package (like nip19/nip34).
add_library(nip82 src/nip82.c src/filter.c src/platform.c src/version.c)
nostrc_library_visibility(nip82 NOSTR_NIP82_API
  nostr/nip82/export.h "${CMAKE_INSTALL_INCLUDEDIR}/nostr/nip82")
target_include_directories(nip82 PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
target_link_libraries(nip82 PUBLIC nostr)

declare_component_version(nip82 0 1 0)
set_target_properties(nip82 PROPERTIES
  COMPONENT_VERSION_HEADER_INSTALL_DIR "${CMAKE_INSTALL_INCLUDEDIR}/nostr")
apply_versioning(nip82)
install(TARGETS nip82
  ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
  LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
  RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})

if(BUILD_TESTING)
  add_executable(test_nip82 tests/test_nip82.c)
  target_link_libraries(test_nip82 PRIVATE nip82)
  add_test(NAME test_nip82 COMMAND test_nip82 "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
  find_program(NIP82_DPKG dpkg)
  find_package(Python3 QUIET COMPONENTS Interpreter)
  if(NIP82_DPKG AND Python3_Interpreter_FOUND)
    add_test(NAME test_nip82_dpkg COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/check_dpkg.py"
      "$<TARGET_FILE:test_nip82>" "${NIP82_DPKG}")
  endif()
endif()
