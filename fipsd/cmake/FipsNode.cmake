# libfipsnode (nostrc-n64iq.7/.8): the embedded FIPS node library, built from
# fipsd_lib (the same sources as the daemon) plus src/embed/. Public API:
# include/fips/node.h, nothing else.
#
#   fipsnode         shared library; exports exactly FIPSNODE_EXPORTS (a
#                    version script / exported-symbols list, checked after
#                    each link); the archives inside it (fipsd_lib, libgo,
#                    lwIP, libnostr, libfips-core) stay hidden.
#   fipsnode_static  libfipsnode.a, ONE archive holding the API and every
#                    in-tree archive it needs. Where the toolchain can
#                    partially link (ELF, Mach-O) it is a single relocatable
#                    object whose only global definitions are FIPSNODE_EXPORTS,
#                    so a host linking it statically sees no fipsd, libgo or
#                    lwIP names either. MinGW, which has no partial link,
#                    merges the member archives and renames every other
#                    global name into "fipsnode." (FipsNodeArchive.cmake).
#   libfipsnode.pc / libfipsnode-static.pc   pkg-config for each.
#
# Both depend on system libraries only (libsodium, libsecp256k1, OpenSSL,
# yaml, jansson, libnostr's own): the in-tree archives are found on the link
# graph once the whole tree has been configured (fipsnode_finish below), the
# system libraries of the static .pc read off the shared library's actual
# dependencies at build time.
include_guard(GLOBAL)

declare_component_version(fipsnode 0 2 0)
set(fipsnode_SOVERSION 0)
set(FIPSNODE_EXPORTS
  fips_node_abi_version fips_node_version
  fips_node_config_new fips_node_config_free fips_node_config_set_yaml fips_node_config_set_secret_key
  fips_node_config_set_state_dir fips_node_config_set_log fips_node_config_set_workers
  fips_node_config_set_stop_bounds fips_node_config_set_lan_report_only
  fips_node_create fips_node_start fips_node_stop fips_node_destroy
  fips_node_status_get fips_node_peer_status fips_node_peer_add fips_node_peer_remove fips_node_peer_connect
  fips_node_event_fd fips_node_next_event fips_node_lan_snapshot
  fips_stream_connect fips_stream_listen fips_listener_port fips_listener_fd fips_stream_accept
  fips_listener_close)
set(FIPSNODE_SOURCES src/embed/node.c src/embed/status.c src/embed/stream.c src/embed/wake.c)

function(fipsnode_common target)
  set_target_properties(${target} PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED YES C_EXTENSIONS NO
    C_VISIBILITY_PRESET hidden POSITION_INDEPENDENT_CODE ON)
  target_include_directories(${target} PUBLIC
    "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>" "$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>")
  target_include_directories(${target} PRIVATE "${fipsnode_VERSION_HEADER_DIR}")
  target_link_libraries(${target} PRIVATE fipsd_lib)
  apply_warnings(${target})
endfunction()

# libnostr's JSON backend (libjson/src/json.c), compiled into libfipsnode.
# libnostr-json, the shared library fipsd links (through nip11), resolves
# libnostr's API from the host image on ELF (libjson/CMakeLists.txt) -- and
# libfipsnode keeps its libnostr hidden, so that library cannot load beside
# it. The private copy here is hidden too and its constructor registers it
# with libfipsnode's own libnostr, the copy fipsd's code calls; the shared
# link then no longer needs libnostr-json at all. On Windows the stock
# nip11 objects use DLL import thunks for the JSON calls, so compile a
# private NIP-11 object for both libfipsnode variants with static JSON calls.
add_library(fipsnode_json OBJECT "${PROJECT_SOURCE_DIR}/../libjson/src/json.c")
set_target_properties(fipsnode_json PROPERTIES C_VISIBILITY_PRESET hidden POSITION_INDEPENDENT_CODE ON)
target_include_directories(fipsnode_json PRIVATE "$<TARGET_PROPERTY:nostr_json,INCLUDE_DIRECTORIES>")
target_compile_definitions(fipsnode_json PRIVATE NOSTR_JSON_STATIC_DEFINE
  "$<TARGET_PROPERTY:nostr_json,COMPILE_DEFINITIONS>")
target_compile_options(fipsnode_json PRIVATE "$<TARGET_PROPERTY:nostr_json,COMPILE_OPTIONS>")
if(WIN32)
  target_link_libraries(fipsnode_json PRIVATE libnostr)
  add_library(fipsnode_nip11 OBJECT "$<TARGET_PROPERTY:nip11,SOURCES>")
  target_link_libraries(fipsnode_nip11 PRIVATE nip11)
  target_compile_definitions(fipsnode_nip11 PRIVATE NOSTR_JSON_STATIC_DEFINE)
endif()

# ---- shared ----
add_library(fipsnode SHARED ${FIPSNODE_SOURCES} $<TARGET_OBJECTS:fipsnode_json>)
if(WIN32)
  target_sources(fipsnode PRIVATE $<TARGET_OBJECTS:fipsnode_nip11>)
endif()
fipsnode_common(fipsnode)
target_compile_definitions(fipsnode PRIVATE FIPS_NODE_BUILDING)
set_target_properties(fipsnode PROPERTIES OUTPUT_NAME fipsnode
  PUBLIC_HEADER "${CMAKE_CURRENT_SOURCE_DIR}/include/fips/node.h")
# VERSION/SOVERSION only: fipsnode-version.h is internal (fips_node_version()).
set_target_properties(fipsnode PROPERTIES VERSION "${fipsnode_VERSION}" SOVERSION "${fipsnode_SOVERSION}")
list(SORT FIPSNODE_EXPORTS)
set(_fipsnode_list "${CMAKE_CURRENT_BINARY_DIR}/fipsnode-exports")
set(_fipsnode_sanitized OFF)
if(GO_ENABLE_ASAN OR GO_ENABLE_UBSAN OR GO_ENABLE_TSAN)
  set(_fipsnode_sanitized ON)
endif()
if(APPLE)
  list(TRANSFORM FIPSNODE_EXPORTS PREPEND "_" OUTPUT_VARIABLE _fipsnode_macho)
  list(JOIN _fipsnode_macho "\n" _fipsnode_body)
  file(WRITE "${_fipsnode_list}.txt" "${_fipsnode_body}\n")
  target_link_options(fipsnode PRIVATE "LINKER:-exported_symbols_list,${_fipsnode_list}.txt"
    "LINKER:-dead_strip_dylibs")
  set_property(TARGET fipsnode APPEND PROPERTY LINK_DEPENDS "${_fipsnode_list}.txt")
elseif(UNIX)
  list(JOIN FIPSNODE_EXPORTS ";\n    " _fipsnode_body)
  file(WRITE "${_fipsnode_list}.map" "{\n  global:\n    ${_fipsnode_body};\n  local: *;\n};\n")
  target_link_options(fipsnode PRIVATE "LINKER:--version-script=${_fipsnode_list}.map"
    "LINKER:--exclude-libs,ALL" "LINKER:--as-needed")
  if(NOT _fipsnode_sanitized)
    target_link_options(fipsnode PRIVATE "LINKER:-z,defs")
  endif()
  set_property(TARGET fipsnode APPEND PROPERTY LINK_DEPENDS "${_fipsnode_list}.map")
endif()
if(CMAKE_NM AND NOT WIN32)
  list(JOIN FIPSNODE_EXPORTS "," _fipsnode_expected)
  add_custom_command(TARGET fipsnode POST_BUILD
    COMMAND "${CMAKE_COMMAND}" "-DNM=${CMAKE_NM}" "-DAPPLE=${APPLE}"
            "-DMODULE=$<TARGET_FILE:fipsnode>" "-DEXPECTED=${_fipsnode_expected}"
            -P "${PROJECT_SOURCE_DIR}/../cmake/NostrcCheckModuleExports.cmake"
    COMMENT "libfipsnode: checking the exported symbol set"
    VERBATIM)
endif()

# ---- static: the API objects, then one archive (fipsnode_finish) ----
add_library(fipsnode_objects OBJECT ${FIPSNODE_SOURCES})
fipsnode_common(fipsnode_objects)
target_compile_definitions(fipsnode_objects PRIVATE FIPS_NODE_STATIC)
set(FIPSNODE_STATIC_ARCHIVE "${CMAKE_CURRENT_BINARY_DIR}/${CMAKE_STATIC_LIBRARY_PREFIX}fipsnode${CMAKE_STATIC_LIBRARY_SUFFIX}")
# What a host links the archive with: the targets below use it in-tree.
set_property(GLOBAL PROPERTY FIPSNODE_STATIC_ARCHIVE "${FIPSNODE_STATIC_ARCHIVE}")
set_property(GLOBAL PROPERTY FIPSNODE_BINARY_DIR "${CMAKE_CURRENT_BINARY_DIR}")
set_property(GLOBAL PROPERTY FIPSNODE_EXPORTS "${FIPSNODE_EXPORTS}")
add_library(fipsnode_static STATIC IMPORTED GLOBAL)
set_target_properties(fipsnode_static PROPERTIES IMPORTED_LOCATION "${FIPSNODE_STATIC_ARCHIVE}"
  INTERFACE_INCLUDE_DIRECTORIES "${CMAKE_CURRENT_SOURCE_DIR}/include"
  INTERFACE_COMPILE_DEFINITIONS FIPS_NODE_STATIC)

# The in-tree archives in fipsd_lib's link closure, in link order (fipsd's
# own link order matters: go_fiber's hooks precede libgo's weak stubs), plus
# in-tree object and shared libraries. System libraries are not collected
# here: a static host takes them from the static .pc, which is written from
# the shared library's actual dependencies at build time.
function(_fipsnode_walk item)
  # One MATCHES per if(): a failed match clears CMAKE_MATCH_1.
  if(item MATCHES "^\\$<LINK_ONLY:(.*)>$")
    set(item "${CMAKE_MATCH_1}")
  endif()
  if(item MATCHES "^\\$<BUILD_INTERFACE:(.*)>$")
    set(item "${CMAKE_MATCH_1}")
  endif()
  if(item STREQUAL "" OR item MATCHES "^[$:-]" OR IS_ABSOLUTE "${item}" OR NOT TARGET "${item}")
    return()
  endif()
  get_property(_seen GLOBAL PROPERTY _FIPSNODE_SEEN)
  if("${item}" IN_LIST _seen)
    return()
  endif()
  set_property(GLOBAL APPEND PROPERTY _FIPSNODE_SEEN "${item}")
  get_target_property(_aliased "${item}" ALIASED_TARGET)
  if(_aliased)
    _fipsnode_walk("${_aliased}")
    return()
  endif()
  get_target_property(_imported "${item}" IMPORTED)
  if(_imported)
    return()
  endif()
  get_target_property(_type "${item}" TYPE)
  if(_type STREQUAL "STATIC_LIBRARY")
    set_property(GLOBAL APPEND PROPERTY _FIPSNODE_ARCHIVES "${item}")
  elseif(_type STREQUAL "OBJECT_LIBRARY")
    set_property(GLOBAL APPEND PROPERTY _FIPSNODE_OBJECTS "${item}")
  elseif(_type STREQUAL "SHARED_LIBRARY")
    return()   # libnostr-json: replaced by fipsnode_json (above)
  endif()
  get_target_property(_iface "${item}" INTERFACE_LINK_LIBRARIES)
  if(_iface)
    foreach(_dep IN LISTS _iface)
      _fipsnode_walk("${_dep}")
    endforeach()
  endif()
endfunction()

# Deferred to the end of the top-level configure, when every in-tree target
# exists and its link interface is final.
function(fipsnode_finish)
  get_property(FIPSNODE_STATIC_ARCHIVE GLOBAL PROPERTY FIPSNODE_STATIC_ARCHIVE)
  get_property(_bin GLOBAL PROPERTY FIPSNODE_BINARY_DIR)
  get_property(_exports GLOBAL PROPERTY FIPSNODE_EXPORTS)
  set_property(GLOBAL PROPERTY _FIPSNODE_SEEN "")
  _fipsnode_walk(fipsd_lib)
  get_property(_archives GLOBAL PROPERTY _FIPSNODE_ARCHIVES)
  get_property(_objects GLOBAL PROPERTY _FIPSNODE_OBJECTS)
  set(_inputs "$<TARGET_OBJECTS:fipsnode_objects>")
  set(_depends fipsnode_objects fipsnode)
  list(APPEND _inputs "$<TARGET_OBJECTS:fipsnode_json>")
  list(APPEND _depends fipsnode_json)
  if(WIN32)
    list(APPEND _inputs "$<TARGET_OBJECTS:fipsnode_nip11>")
    list(APPEND _depends fipsnode_nip11)
    list(REMOVE_ITEM _archives nip11)  # replaced by the private objects
  endif()
  foreach(_o IN LISTS _objects)
    list(APPEND _inputs "$<TARGET_OBJECTS:${_o}>")
    list(APPEND _depends "${_o}")
  endforeach()
  set(_archive_files "")
  foreach(_a IN LISTS _archives)
    list(APPEND _archive_files "$<TARGET_FILE:${_a}>")
    list(APPEND _depends "${_a}")
  endforeach()
  string(REPLACE ";" "," _exports "${_exports}")
  set(_list_dir "${CMAKE_CURRENT_FUNCTION_LIST_DIR}")
  add_custom_command(OUTPUT "${FIPSNODE_STATIC_ARCHIVE}" "${_bin}/libfipsnode-static.pc"
    COMMAND "${CMAKE_COMMAND}" "-DOUTPUT=${FIPSNODE_STATIC_ARCHIVE}" "-DOBJECT=${_bin}/fipsnode-static.o"
            "-DLINKER=${CMAKE_LINKER}" "-DAR=${CMAKE_AR}" "-DRANLIB=${CMAKE_RANLIB}" "-DOBJCOPY=${CMAKE_OBJCOPY}"
            "-DNM=${CMAKE_NM}" "-DAPPLE=${APPLE}" "-DWIN32=${WIN32}" "-DOSX_ARCH=${CMAKE_OSX_ARCHITECTURES}"
            "-DEXPORTS=${_exports}" "-DINPUTS=$<JOIN:${_inputs},|>" "-DARCHIVES=$<JOIN:${_archive_files},|>"
            -P "${_list_dir}/FipsNodeArchive.cmake"
    COMMAND "${CMAKE_COMMAND}" "-DSHARED=$<TARGET_FILE:fipsnode>" "-DCC=${CMAKE_C_COMPILER}" "-DOBJDUMP=${CMAKE_OBJDUMP}"
            "-DAPPLE=${APPLE}" "-DWIN32=${WIN32}"
            "-DTEMPLATE=${_bin}/libfipsnode-static.pc.in" "-DOUTPUT=${_bin}/libfipsnode-static.pc"
            -P "${_list_dir}/FipsNodePcLibs.cmake"
    DEPENDS ${_depends} "${_list_dir}/FipsNodeArchive.cmake" "${_list_dir}/FipsNodePcLibs.cmake"
            "${_bin}/libfipsnode-static.pc.in"
    COMMENT "libfipsnode: building the static archive and its pkg-config file"
    VERBATIM COMMAND_EXPAND_LISTS)
  add_custom_target(fipsnode_static_archive ALL DEPENDS "${FIPSNODE_STATIC_ARCHIVE}" "${_bin}/libfipsnode-static.pc")
  add_dependencies(fipsnode_static fipsnode_static_archive)
endfunction()

# In-tree hosts of the archive (the tests) take the system libraries from
# fipsd_lib's interface, after the archive: every fipsd, libgo, lwIP and
# libfips-core symbol is already defined inside it (FipsNodeArchive.cmake
# fails otherwise), so only system symbols reach those libraries.
set_property(TARGET fipsnode_static PROPERTY INTERFACE_LINK_LIBRARIES "$<LINK_ONLY:fipsd_lib>")
# Relocatable: the prefix is found from the .pc file's own directory, so a
# tree installed with `cmake --install --prefix` or copied elsewhere works.
if(IS_ABSOLUTE "${CMAKE_INSTALL_LIBDIR}" OR IS_ABSOLUTE "${CMAKE_INSTALL_INCLUDEDIR}")
  set(FIPSNODE_PC_PREFIX "${CMAKE_INSTALL_PREFIX}")
  set(FIPSNODE_PC_LIBDIR "${CMAKE_INSTALL_FULL_LIBDIR}")
  set(FIPSNODE_PC_INCLUDEDIR "${CMAKE_INSTALL_FULL_INCLUDEDIR}")
else()
  file(RELATIVE_PATH _fipsnode_up "/prefix/${CMAKE_INSTALL_LIBDIR}/pkgconfig" "/prefix")
  set(FIPSNODE_PC_PREFIX "\${pcfiledir}/${_fipsnode_up}")
  set(FIPSNODE_PC_LIBDIR "\${prefix}/${CMAKE_INSTALL_LIBDIR}")
  set(FIPSNODE_PC_INCLUDEDIR "\${prefix}/${CMAKE_INSTALL_INCLUDEDIR}")
endif()
configure_file("${CMAKE_CURRENT_LIST_DIR}/../libfipsnode.pc.in" "${CMAKE_CURRENT_BINARY_DIR}/libfipsnode.pc" @ONLY)
# Everything but the system libraries now; those at build time.
set(FIPSNODE_PC_STATIC_LIBS "@FIPSNODE_PC_STATIC_LIBS@")
configure_file("${CMAKE_CURRENT_LIST_DIR}/../libfipsnode-static.pc.in"
  "${CMAKE_CURRENT_BINARY_DIR}/libfipsnode-static.pc.in" @ONLY)

# Component fipsnode: the library alone, installable from a tree that built
# only fipsnode and fipsnode_static_archive (the full install also needs fipsd,
# fipsctl, libfipsnative and the rest built):
#   cmake --install <build>/fipsd --component fipsnode --prefix <prefix>
install(TARGETS fipsnode COMPONENT fipsnode
  ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}"
  LIBRARY DESTINATION "${CMAKE_INSTALL_LIBDIR}"
  RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}"
  PUBLIC_HEADER DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/fips")
# The archive goes in a directory of its own (libfipsnode-static.pc.in says why).
install(FILES "${FIPSNODE_STATIC_ARCHIVE}" DESTINATION "${CMAKE_INSTALL_LIBDIR}/fipsnode-static" COMPONENT fipsnode)
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/libfipsnode.pc" "${CMAKE_CURRENT_BINARY_DIR}/libfipsnode-static.pc"
  DESTINATION "${CMAKE_INSTALL_LIBDIR}/pkgconfig" COMPONENT fipsnode)
cmake_language(DEFER DIRECTORY "${CMAKE_SOURCE_DIR}" CALL fipsnode_finish)
