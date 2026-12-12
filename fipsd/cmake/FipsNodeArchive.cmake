# cmake -DOUTPUT=<lib.a> -DOBJECT=<tmp.o> -DLINKER= -DAR= -DRANLIB= -DOBJCOPY= -DAPPLE= -DWIN32=
#       -DOSX_ARCH= -DEXPORTS=a,b -DINPUTS=x.o|y.o -DARCHIVES=a.a|b.a -P FipsNodeArchive.cmake
# libfipsnode's static archive (FipsNode.cmake). ELF and Mach-O: partially
# link the API objects with the archive members they need into one object,
# keep only EXPORTS global, and archive that. MinGW (no partial link in lld's
# COFF port): merge the API objects and the member archives as they are.
# A -P script starts with every policy unset: the project's, for if(TRUE).
cmake_minimum_required(VERSION 3.22)
string(REPLACE "|" ";" INPUTS "${INPUTS}")
string(REPLACE "|" ";" ARCHIVES "${ARCHIVES}")
string(REPLACE "," ";" EXPORTS "${EXPORTS}")
get_filename_component(_dir "${OBJECT}" DIRECTORY)
file(REMOVE "${OUTPUT}" "${OBJECT}")

function(run)
  execute_process(COMMAND ${ARGV} RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
  if(NOT _rc EQUAL 0)
    list(JOIN ARGV " " _cmd)
    message(FATAL_ERROR "libfipsnode archive: ${_cmd}\n${_out}${_err}")
  endif()
endfunction()

if(WIN32)
  set(_mri "${_dir}/fipsnode-static.mri")
  set(_script "CREATE ${OUTPUT}\n")
  foreach(_o IN LISTS INPUTS)
    string(APPEND _script "ADDMOD ${_o}\n")
  endforeach()
  foreach(_a IN LISTS ARCHIVES)
    string(APPEND _script "ADDLIB ${_a}\n")
  endforeach()
  string(APPEND _script "SAVE\nEND\n")
  file(WRITE "${_mri}" "${_script}")
  execute_process(COMMAND "${AR}" -M INPUT_FILE "${_mri}" RESULT_VARIABLE _rc ERROR_VARIABLE _err)
  if(NOT _rc EQUAL 0)
    message(FATAL_ERROR "libfipsnode archive: ${AR} -M failed: ${_err}")
  endif()
  return()
endif()

# An ASan-instrumented image registers its globals once, guarded by the
# hidden ___asan_globals_registered flag that every instrumented object
# shares. Localizing it would give libfipsnode.a a second flag: the host's
# image would register every global twice and ASan reports each one as an
# odr-violation. It stays global (still hidden) when the inputs carry it.
set(_keep ${EXPORTS})
set(_asan OFF)
execute_process(COMMAND "${NM}" ${INPUTS} OUTPUT_VARIABLE _defined ERROR_QUIET)
if(_defined MATCHES "[ \t]_*___asan_globals_registered")
  list(APPEND _keep ___asan_globals_registered)
  set(_asan ON)
endif()

if(APPLE)
  set(_list "${_dir}/fipsnode-static-exports.txt")
  list(TRANSFORM _keep PREPEND "_" OUTPUT_VARIABLE _names)
  list(JOIN _names "\n" _body)
  file(WRITE "${_list}" "${_body}\n")
  set(_arch "")
  if(OSX_ARCH)
    foreach(_a IN LISTS OSX_ARCH)
      list(APPEND _arch -arch "${_a}")
    endforeach()
  else()
    execute_process(COMMAND uname -m OUTPUT_VARIABLE _m OUTPUT_STRIP_TRAILING_WHITESPACE)
    set(_arch -arch "${_m}")
  endif()
  # -x drops the now-local symbols. Besides shrinking the archive, it keeps
  # consumers' ld from warning about debug notes it cannot pin to libgo's
  # absolute assembler constants (GOF_OFF_*). It drops private externs as
  # well, ASan's flag among them, so instrumented builds keep their locals.
  set(_strip -x)
  if(_asan)
    set(_strip "")
  endif()
  run("${LINKER}" -r ${_strip} ${_arch} -o "${OBJECT}" ${INPUTS} ${ARCHIVES} -exported_symbols_list "${_list}")
else()
  set(_list "${_dir}/fipsnode-static-exports.txt")
  list(JOIN _keep "\n" _body)
  file(WRITE "${_list}" "${_body}\n")
  run("${LINKER}" -r -o "${OBJECT}" ${INPUTS} --start-group ${ARCHIVES} --end-group)
  run("${OBJCOPY}" "--keep-global-symbols=${_list}" "${OBJECT}")
endif()
# Nothing of the node itself may be left for the host to define: every
# fipsd, libgo, lwIP and libfips-core symbol must come from inside.
execute_process(COMMAND "${NM}" -u "${OBJECT}" OUTPUT_VARIABLE _undefined RESULT_VARIABLE _rc)
if(NOT _rc EQUAL 0)
  message(FATAL_ERROR "libfipsnode archive: ${NM} -u failed")
endif()
string(REGEX MATCHALL "(^|\n)[ \tU]*_?(fipsd_|gof_|go_|fips_|lwip_)[A-Za-z0-9_]*" _leaks "${_undefined}")
if(_leaks)
  string(REGEX REPLACE "[ \tU\n]+" " " _leaks "${_leaks}")
  message(FATAL_ERROR "libfipsnode archive: undefined node symbols:${_leaks}")
endif()
run("${AR}" rc "${OUTPUT}" "${OBJECT}")
run("${RANLIB}" "${OUTPUT}")
