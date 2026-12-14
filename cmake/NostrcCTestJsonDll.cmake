# Include after registering tests that consume the build-tree JSON DLL.
if(WIN32 AND TARGET nostr_json)
  get_property(_nostrc_json_dll_tests DIRECTORY PROPERTY TESTS)
  if(_nostrc_json_dll_tests)
    set_property(TEST ${_nostrc_json_dll_tests} APPEND PROPERTY ENVIRONMENT_MODIFICATION
      "PATH=path_list_prepend:$<TARGET_FILE_DIR:nostr_json>")
  endif()
  unset(_nostrc_json_dll_tests)
endif()
