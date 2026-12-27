include(NostrcVisibility)

foreach(dep IN ITEMS nostr nostr_json nip11 nostr_nip44_core nostr_nip46_core
                     nostr_nip59_core nostr_nip17_core)
  if(NOT TARGET ${dep})
    message(FATAL_ERROR "BUILD_NOSTR_FACADE requires target ${dep} (enable NIP-11/17/44/46/59)")
  endif()
endforeach()
# Keep the facade's public export surface separate from the core and NIP
# libraries; only the bindings declared in facade.h cross this ABI.
if(NOT BUILD_SHARED_LIBS)
  message(FATAL_ERROR "BUILD_NOSTR_FACADE requires BUILD_SHARED_LIBS=ON")
endif()

find_package(Threads REQUIRED)
add_library(nostr-facade SHARED facade.c relay.c)
declare_component_version(nostr-facade 1 1 0)
set_target_properties(nostr-facade PROPERTIES SOVERSION 1)
nostrc_library_visibility(nostr-facade NOSTR_FACADE_API
  nostr/facade/export.h "${CMAKE_INSTALL_INCLUDEDIR}/nostr/facade")
# Embedded object libraries deliberately retain their own default visibility.
# Filter them out of the facade's dynamic export table, not just its header.
if(APPLE)
  set(_export_map "${CMAKE_CURRENT_SOURCE_DIR}/exports.macos")
  target_link_options(nostr-facade PRIVATE "LINKER:-exported_symbols_list,${_export_map}")
elseif(UNIX)
  set(_export_map "${CMAKE_CURRENT_SOURCE_DIR}/exports.elf")
  target_link_options(nostr-facade PRIVATE "LINKER:--version-script=${_export_map}")
endif()
if(_export_map)
  set_property(TARGET nostr-facade APPEND PROPERTY LINK_DEPENDS "${_export_map}")
endif()
target_compile_features(nostr-facade PRIVATE c_std_11)
target_include_directories(nostr-facade PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
  PRIVATE "${PROJECT_SOURCE_DIR}/nips/nip17/src")
target_link_libraries(nostr-facade PRIVATE nostr nostr_json nip11 nostr_nip44_core
  nostr_nip46_core nostr_nip59_core nostr_nip17_core Threads::Threads)
install(TARGETS nostr-facade)
install(FILES include/nostr/facade.h DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/nostr")

if(BUILD_TESTING)
  add_executable(test_nostr_facade smoke.c)
  target_link_libraries(test_nostr_facade PRIVATE nostr-facade)
  add_test(NAME test_nostr_facade COMMAND test_nostr_facade)
  add_executable(test_nostr_facade_remote_plaintext test_remote_plaintext.c)
  target_link_libraries(test_nostr_facade_remote_plaintext PRIVATE nostr-facade nostr_nip17_core)
  add_test(NAME test_nostr_facade_remote_plaintext COMMAND test_nostr_facade_remote_plaintext)
  set_tests_properties(test_nostr_facade test_nostr_facade_remote_plaintext PROPERTIES TIMEOUT 30)
  if(WIN32)
    foreach(dep IN ITEMS nostr nostr_json libgo nip11)
      set_property(TEST test_nostr_facade test_nostr_facade_remote_plaintext APPEND PROPERTY ENVIRONMENT_MODIFICATION
        "PATH=path_list_prepend:$<TARGET_FILE_DIR:${dep}>")
    endforeach()
    find_program(NOSTR_FACADE_LLVM_READOBJ llvm-readobj)
    if(NOSTR_FACADE_LLVM_READOBJ AND TARGET nip42)
      add_dependencies(test_nostr_facade nip42)
      add_test(NAME test_nostrc_windows_link_imports COMMAND "${CMAKE_COMMAND}"
        "-DREADOBJ=${NOSTR_FACADE_LLVM_READOBJ}"
        "-DNOSTR_DLL=$<TARGET_FILE:nostr>" "-DNIP42_DLL=$<TARGET_FILE:nip42>"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/check-windows-imports.cmake")
    endif()
  endif()
endif()
