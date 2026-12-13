# The n64iq acceptance, out of tree (nostrc-n64iq.9): install only the
# fipsnode component of this build into a scratch prefix, build the example
# fipsd/examples/fipsnode as a separate project that finds libfipsnode through
# pkg-config alone, then have two copies of it, in two unprivileged processes,
# exchange data (fipsnode_two_process).
#
#   cmake -DVARIANT=shared|static -DFIPSD_BINARY_DIR=<build>/fipsd -DLIBDIR=lib
#         -DEXAMPLE_DIR=<src>/fipsd/examples/fipsnode -DWORK_DIR=<scratch>
#         -DDRIVER=<fipsnode_two_process> -DGENERATOR=... -DMAKE_PROGRAM=...
#         -DC_COMPILER=... [-DC_FLAGS=...] [-DLINK_FLAGS=...] [-DEXE_SUFFIX=.exe]
#         -P fipsnode_out_of_tree.cmake
#
# Each variant gets a prefix of its own holding only what its .pc file names:
# the shared variant's has no libfipsnode.a and the static variant's no shared
# library, so a .pc that leaned on the other file would fail to link. On
# Windows (nostrc-n64iq.18) the shared library is bin/libfipsnode.dll with its
# import library lib/libfipsnode.dll.a, and the shared variant runs with only
# the prefix's bin/ added to PATH, where the loader finds the DLL.
cmake_minimum_required(VERSION 3.20)
foreach(_v VARIANT FIPSD_BINARY_DIR LIBDIR EXAMPLE_DIR WORK_DIR DRIVER GENERATOR C_COMPILER)
  if(NOT DEFINED ${_v} OR "${${_v}}" STREQUAL "")
    message(FATAL_ERROR "fipsnode_out_of_tree: -D${_v}= is required")
  endif()
endforeach()
if(NOT WORK_DIR MATCHES "/fipsnode-oot-(shared|static)$")
  message(FATAL_ERROR "fipsnode_out_of_tree: refusing to clear ${WORK_DIR}")
endif()

function(run what)
  execute_process(COMMAND ${ARGN} RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _out)
  if(NOT _rc EQUAL 0)
    message(FATAL_ERROR "fipsnode_out_of_tree (${VARIANT}): ${what} failed (${_rc}):\n${_out}")
  endif()
  set(run_output "${_out}" PARENT_SCOPE)
endfunction()

file(REMOVE_RECURSE "${WORK_DIR}")
set(_prefix "${WORK_DIR}/prefix")
run("cmake --install --component fipsnode"
  "${CMAKE_COMMAND}" --install "${FIPSD_BINARY_DIR}" --component fipsnode --prefix "${_prefix}")

# The component is the library and nothing else: its header, the shared
# library (and its links), the archive (alone in fipsnode-static/) and the
# two .pc files.
file(GLOB_RECURSE _installed RELATIVE "${_prefix}" LIST_DIRECTORIES false "${_prefix}/*")
set(_shared "")
foreach(_f IN LISTS _installed)
  if(_f MATCHES "^${LIBDIR}/libfipsnode(\\.[0-9]+)*\\.(so|dylib)(\\.[0-9]+)*$"
     OR _f MATCHES "^(bin/libfipsnode\\.dll|${LIBDIR}/libfipsnode\\.dll\\.a)$")
    list(APPEND _shared "${_prefix}/${_f}")
  elseif(NOT _f MATCHES "^(include/fips/node\\.h|${LIBDIR}/fipsnode-static/libfipsnode\\.a|${LIBDIR}/pkgconfig/libfipsnode(-static)?\\.pc)$")
    message(FATAL_ERROR "fipsnode_out_of_tree: the fipsnode component installed ${_f}")
  endif()
endforeach()
foreach(_f include/fips/node.h ${LIBDIR}/fipsnode-static/libfipsnode.a ${LIBDIR}/pkgconfig/libfipsnode.pc
           ${LIBDIR}/pkgconfig/libfipsnode-static.pc)
  if(NOT EXISTS "${_prefix}/${_f}")
    message(FATAL_ERROR "fipsnode_out_of_tree: the fipsnode component did not install ${_f}")
  endif()
endforeach()
if(NOT _shared)
  message(FATAL_ERROR "fipsnode_out_of_tree: the fipsnode component installed no shared library")
endif()
if(VARIANT STREQUAL "static")
  file(REMOVE ${_shared})
  set(_option ON)
  set(_module libfipsnode-static)
else()
  file(REMOVE "${_prefix}/${LIBDIR}/fipsnode-static/libfipsnode.a")
  set(_option OFF)
  set(_module libfipsnode)
endif()

# pkg-config sees this prefix first (the .pc files are relocatable), and the
# library it reports is the one just installed.
set(_env "${CMAKE_COMMAND}" -E env "PKG_CONFIG_PATH=${_prefix}/${LIBDIR}/pkgconfig")
find_program(_pkg_config NAMES pkg-config pkgconf REQUIRED)
run("pkg-config ${_module}" ${_env} "${_pkg_config}" --variable=libdir ${_module})
string(STRIP "${run_output}" _pc_libdir)
file(REAL_PATH "${_pc_libdir}" _pc_libdir)
file(REAL_PATH "${_prefix}/${LIBDIR}" _want_libdir)
if(NOT _pc_libdir STREQUAL _want_libdir)
  message(FATAL_ERROR "fipsnode_out_of_tree: pkg-config resolved ${_module} to ${_pc_libdir}, not ${_want_libdir}")
endif()
# Neither .pc talks the linker past duplicate symbols.
run("pkg-config --libs ${_module}" ${_env} "${_pkg_config}" --libs ${_module})
if(run_output MATCHES "allow-multiple-definition")
  message(FATAL_ERROR "fipsnode_out_of_tree: ${_module} links with --allow-multiple-definition: ${run_output}")
endif()

set(_build "${WORK_DIR}/build")
set(_configure ${_env} "${CMAKE_COMMAND}" -S "${EXAMPLE_DIR}" -B "${_build}" -G "${GENERATOR}"
  "-DCMAKE_C_COMPILER=${C_COMPILER}" "-DFIPSNODE_STATIC=${_option}"
  "-DCMAKE_C_FLAGS=-Wall -Wextra -Werror ${C_FLAGS}" "-DCMAKE_EXE_LINKER_FLAGS=${LINK_FLAGS}")
if(MAKE_PROGRAM)
  list(APPEND _configure "-DCMAKE_MAKE_PROGRAM=${MAKE_PROGRAM}")
endif()
run("configuring the example" ${_configure})
run("building the example" "${CMAKE_COMMAND}" --build "${_build}")
set(_exe "${_build}/fipsnode-exchange${EXE_SUFFIX}")
if(NOT EXISTS "${_exe}")
  message(FATAL_ERROR "fipsnode_out_of_tree: the example build produced no ${_exe}")
endif()

if(CMAKE_HOST_WIN32 AND VARIANT STREQUAL "shared")
  # No RPATH on Windows: the loader looks for libfipsnode.dll on PATH.
  file(TO_NATIVE_PATH "${_prefix}/bin" _bin)
  set(ENV{PATH} "${_bin};$ENV{PATH}")
endif()
execute_process(COMMAND "${DRIVER}" "${_exe}" RESULT_VARIABLE _rc)
if(NOT _rc EQUAL 0)
  message(FATAL_ERROR "fipsnode_out_of_tree (${VARIANT}): the two processes did not exchange their data (${_rc})")
endif()
file(REMOVE_RECURSE "${WORK_DIR}")
message(STATUS "fipsnode_out_of_tree (${VARIANT}): ok")
