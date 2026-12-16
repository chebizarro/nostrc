# cmake -DOUTPUT=<lib.a> -DOBJECT=<tmp.o> -DLINKER= -DAR= -DRANLIB= -DOBJCOPY= -DAPPLE= -DWIN32=
#       -DOSX_ARCH= -DEXPORTS=a,b -DINPUTS=x.o|y.o -DARCHIVES=a.a|b.a -P FipsNodeArchive.cmake
# libfipsnode's static archive (FipsNode.cmake). ELF and Mach-O: partially
# link the API objects with the archive members they need into one object,
# keep only EXPORTS global, and archive that. MinGW: lld's COFF port has no
# partial link and COFF has no hidden visibility, so the API objects and the
# member archives are merged as they are and every other global name defined
# inside is renamed into the "fipsnode." namespace, consistently across the
# members (a dot: no C identifier can define such a name). The host's own
# fipsd, libgo, lwIP or libnostr then neither collides with them nor binds to
# them, as with a localized object (nostrc-n64iq.16).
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

# The node's own names: none may be left undefined for the host to supply.
function(check_undefined undefined)
  string(REGEX MATCHALL "(^|\n)[ \tU]*_?(fipsd_|gof_|go_|fips_|lwip_)[A-Za-z0-9_]*" _leaks "${undefined}")
  if(_leaks)
    string(REGEX REPLACE "[ \tU\n]+" " " _leaks "${_leaks}")
    message(FATAL_ERROR "libfipsnode archive: undefined node symbols:${_leaks}")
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
  # Every external name some member defines, other than EXPORTS. The
  # compiler's helper names follow the name they serve: .refptr.<sym> (a
  # COMDAT pointer to <sym>, shared by name with the host's own .refptr.<sym>
  # for a symbol of the same name) and the import thunk __imp_<sym>; a weak
  # default .weak.<sym>.default.<other> is renamed whole.
  execute_process(COMMAND "${NM}" --defined-only --extern-only "${OUTPUT}"
                  OUTPUT_VARIABLE _defined RESULT_VARIABLE _rc ERROR_QUIET)
  if(NOT _rc EQUAL 0)
    message(FATAL_ERROR "libfipsnode archive: ${NM} --defined-only failed")
  endif()
  string(REGEX MATCHALL "[ \t][A-Z][ \t]+[^ \t\n]+" _entries "${_defined}")
  set(_names "")
  foreach(_e IN LISTS _entries)
    string(REGEX REPLACE "^[ \t][A-Z][ \t]+" "" _n "${_e}")
    list(APPEND _names "${_n}")
  endforeach()
  list(REMOVE_DUPLICATES _names)
  set(_renamed "")
  foreach(_n IN LISTS _names)
    if(NOT _n IN_LIST EXPORTS AND NOT _n MATCHES "^\\.refptr\\.")
      list(APPEND _renamed "${_n}")
    endif()
  endforeach()
  set(_map "")
  foreach(_n IN LISTS _renamed)
    if(_n MATCHES "^\\.weak\\.(.*)$")
      string(APPEND _map "${_n} .weak.fipsnode.${CMAKE_MATCH_1}\n")
    else()
      string(APPEND _map "${_n} fipsnode.${_n}\n.refptr.${_n} .refptr.fipsnode.${_n}\n__imp_${_n} __imp_fipsnode.${_n}\n")
    endif()
  endforeach()
  set(_map_file "${_dir}/fipsnode-static-rename.txt")
  file(WRITE "${_map_file}" "${_map}")
  run("${OBJCOPY}" "--redefine-syms=${_map_file}" "${OUTPUT}")
  run("${RANLIB}" "${OUTPUT}")
  # What is left global: EXPORTS, every one of them (an undecorated COFF
  # target: i686 would prefix '_'), the renamed names, and .refptr.<sym> for
  # a <sym> defined outside (__stack_chk_guard, imported data).
  execute_process(COMMAND "${NM}" --defined-only --extern-only "${OUTPUT}"
                  OUTPUT_VARIABLE _defined RESULT_VARIABLE _rc ERROR_QUIET)
  if(NOT _rc EQUAL 0)
    message(FATAL_ERROR "libfipsnode archive: ${NM} --defined-only failed after the rename")
  endif()
  string(REGEX MATCHALL "[ \t][A-Z][ \t]+[^ \t\n]+" _entries "${_defined}")
  set(_bad "")
  set(_api "")
  foreach(_e IN LISTS _entries)
    string(REGEX REPLACE "^[ \t][A-Z][ \t]+" "" _n "${_e}")
    if(_n IN_LIST EXPORTS)
      list(APPEND _api "${_n}")
    elseif(NOT _n MATCHES "^(\\.weak\\.|\\.refptr\\.)?fipsnode\\." AND NOT _n MATCHES "^\\.refptr\\.")
      list(APPEND _bad "${_n}")
    endif()
  endforeach()
  if(_bad)
    list(REMOVE_DUPLICATES _bad)
    list(JOIN _bad " " _bad)
    message(FATAL_ERROR "libfipsnode archive: global names left outside fipsnode.: ${_bad}")
  endif()
  set(_missing ${EXPORTS})
  list(REMOVE_ITEM _missing ${_api})
  if(_missing)
    list(JOIN _missing " " _missing)
    message(FATAL_ERROR "libfipsnode archive: API calls not defined after the rename: ${_missing}")
  endif()
  # The members' undefined names, without nm's member headers; one member
  # calling another's API function is no leak.
  execute_process(COMMAND "${NM}" --undefined-only "${OUTPUT}" OUTPUT_VARIABLE _out RESULT_VARIABLE _rc ERROR_QUIET)
  if(NOT _rc EQUAL 0)
    message(FATAL_ERROR "libfipsnode archive: ${NM} --undefined-only failed")
  endif()
  string(REGEX MATCHALL "[ \t]U[ \t]+[^ \t\n]+" _entries "${_out}")
  set(_undefined "")
  foreach(_e IN LISTS _entries)
    string(REGEX REPLACE "^[ \t]U[ \t]+" "" _n "${_e}")
    if(NOT _n IN_LIST EXPORTS)
      string(APPEND _undefined "${_n}\n")
    endif()
  endforeach()
  check_undefined("${_undefined}")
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
  # Mach-O emits the ASan guard as a private external common symbol.
  # Leave it tentative so the final link coalesces it with the host guard;
  # listing a private external as an export is rejected by Apple ld.
  list(TRANSFORM EXPORTS PREPEND "_" OUTPUT_VARIABLE _names)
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
  # The group selection inside this private link is final. A host can link
  # the same dependency archives, but its COMDATs must not discard this
  # object's now-local definitions (including compiler-generated .str groups).
  run("${OBJCOPY}" --remove-section=.group "--keep-global-symbols=${_list}" "${OBJECT}")
endif()
# Nothing of the node itself may be left for the host to define: every
# fipsd, libgo, lwIP and libfips-core symbol must come from inside.
execute_process(COMMAND "${NM}" -u "${OBJECT}" OUTPUT_VARIABLE _undefined RESULT_VARIABLE _rc)
if(NOT _rc EQUAL 0)
  message(FATAL_ERROR "libfipsnode archive: ${NM} -u failed")
endif()
check_undefined("${_undefined}")
run("${AR}" rc "${OUTPUT}" "${OBJECT}")
run("${RANLIB}" "${OUTPUT}")
