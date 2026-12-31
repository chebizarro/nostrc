# As in tbx2a, replace two archive members only in the on-demand benchmarks.
# Instrument generated copies so the shipped translation units stay untouched.
set(_queue_dir "${CMAKE_CURRENT_LIST_DIR}")
set(_queue_src "${CMAKE_CURRENT_BINARY_DIR}/ustack_queue")
add_custom_command(OUTPUT "${_queue_src}/stack.c" "${_queue_src}/stream.c"
  COMMAND ${CMAKE_COMMAND} -DSOURCE_DIR=${_queue_dir}/../src/ustack
    -DOUTPUT_DIR=${_queue_src} -P "${_queue_dir}/ustack_queue_instrument.cmake"
  DEPENDS "${_queue_dir}/../src/ustack/stack.c" "${_queue_dir}/../src/ustack/stream.c"
    "${_queue_dir}/ustack_queue_instrument.cmake"
  VERBATIM)
foreach(_suffix IN ITEMS on off)
  set(_bench fipsd_ustack_queue_${_suffix})
  add_library(${_bench}_bridge OBJECT EXCLUDE_FROM_ALL "${_queue_src}/stack.c" "${_queue_src}/stream.c")
  target_include_directories(${_bench}_bridge PRIVATE "${_queue_dir}")
  target_link_libraries(${_bench}_bridge PRIVATE fipsd_lib fipsd_lwip)
  set_target_properties(${_bench}_bridge PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED YES C_EXTENSIONS NO)
  apply_warnings(${_bench}_bridge)
  if(_suffix STREQUAL "on")
    target_compile_definitions(${_bench}_bridge PRIVATE FIPSD_QUEUE_NAGLE_ON=1)
  endif()
  fipsd_unit_test(${_bench} perf_ustack_queue.c)
  target_link_libraries(${_bench} PRIVATE Threads::Threads)
  target_sources(${_bench} PRIVATE $<TARGET_OBJECTS:${_bench}_bridge>)
  set_target_properties(${_bench} PROPERTIES EXCLUDE_FROM_ALL TRUE)
endforeach()
