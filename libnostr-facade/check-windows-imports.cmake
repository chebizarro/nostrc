function(check_import dll pattern)
  execute_process(COMMAND "${READOBJ}" --coff-imports "${dll}"
    RESULT_VARIABLE status OUTPUT_VARIABLE imports)
  if(NOT status EQUAL 0)
    message(FATAL_ERROR "Could not read PE imports of ${dll}")
  endif()
  string(TOLOWER "${imports}" imports)
  if(NOT imports MATCHES "name: ${pattern}[^\n]*[.]dll")
    message(FATAL_ERROR "${dll} does not import ${pattern}")
  endif()
endfunction()

check_import("${NOSTR_DLL}" "ws2_32")
check_import("${NIP42_DLL}" "libcurl")
