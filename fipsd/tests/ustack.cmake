# The userspace TCP stack's tests (nostrc-n64iq.3/.4), shared by the POSIX
# suite (CMakeLists.txt) and the Windows subset (windows.cmake).
find_package(Threads REQUIRED)
fipsd_unit_test(fipsd_ustack_test test_ustack.c)
fipsd_unit_test(fipsd_ustack_assembly_test test_ustack_assembly.c)
target_link_libraries(fipsd_ustack_test PRIVATE Threads::Threads)
target_link_libraries(fipsd_ustack_assembly_test PRIVATE Threads::Threads)
add_dependencies(fipsd_tests fipsd_ustack_test fipsd_ustack_assembly_test)
add_test(NAME FipsdUstackTest COMMAND fipsd_ustack_test)
add_test(NAME FipsdUstackLoopbackTcpTest COMMAND fipsd_ustack_test tcp)
add_test(NAME FipsdUstackAssemblyTest COMMAND fipsd_ustack_assembly_test)
add_test(NAME FipsdUstackNoDelayTest COMMAND fipsd_ustack_test nodelay)
set_tests_properties(FipsdUstackNoDelayTest PROPERTIES TIMEOUT 30
  LABELS "fips;ipv6;node;ustack" ENVIRONMENT "FIPSD_WORKERS=2")
nostrc_describe_test(FipsdUstackNoDelayTest OWNER fipsd TARGETS fipsd_ustack_test)
set_tests_properties(FipsdUstackTest FipsdUstackLoopbackTcpTest FipsdUstackAssemblyTest PROPERTIES TIMEOUT 300
  LABELS "fips;ipv6;node;ustack" ENVIRONMENT "FIPSD_WORKERS=2")
# Stop ordering and close races (nostrc-n64iq.5): one scenario per process.
fipsd_unit_test(fipsd_ustack_stop_test test_ustack_stop.c)
target_link_libraries(fipsd_ustack_stop_test PRIVATE Threads::Threads)
add_dependencies(fipsd_tests fipsd_ustack_stop_test)
foreach(_case IN ITEMS Transfers Busy HalfOpen Connecting)
  string(TOLOWER "${_case}" _arg)
  add_test(NAME FipsdUstackStop${_case}Test COMMAND fipsd_ustack_stop_test ${_arg})
  add_test(NAME FipsdUstackStop${_case}LoopbackTcpTest COMMAND fipsd_ustack_stop_test ${_arg} tcp)
  set_tests_properties(FipsdUstackStop${_case}Test FipsdUstackStop${_case}LoopbackTcpTest PROPERTIES
    TIMEOUT 300 LABELS "fips;ipv6;node;ustack" ENVIRONMENT "FIPSD_WORKERS=2")
endforeach()
# Connections the application closed while the peer stays silent (nostrc-n64iq.14).
fipsd_unit_test(fipsd_ustack_orphan_test test_ustack_orphan.c)
target_link_libraries(fipsd_ustack_orphan_test PRIVATE Threads::Threads)
add_dependencies(fipsd_tests fipsd_ustack_orphan_test)
add_test(NAME FipsdUstackOrphanTest COMMAND fipsd_ustack_orphan_test)
add_test(NAME FipsdUstackOrphanLoopbackTcpTest COMMAND fipsd_ustack_orphan_test tcp)
set_tests_properties(FipsdUstackOrphanTest FipsdUstackOrphanLoopbackTcpTest PROPERTIES TIMEOUT 300
  LABELS "fips;ipv6;node;ustack" ENVIRONMENT "FIPSD_WORKERS=2")
# A full packet pipe is back-pressure, not loss (nostrc-rm89s): small pipes
# and mailboxes, streams both ways.
# Drive the netif refusal and TCP timers directly, without a wall-clock race.
fipsd_unit_test(fipsd_ustack_backpressure_timer_test test_ustack_backpressure_timer.c)
target_link_libraries(fipsd_ustack_backpressure_timer_test PRIVATE fipsd_lwip)
add_dependencies(fipsd_tests fipsd_ustack_backpressure_timer_test)
add_test(NAME FipsdUstackBackpressureTimerTest COMMAND fipsd_ustack_backpressure_timer_test)
set_tests_properties(FipsdUstackBackpressureTimerTest PROPERTIES LABELS "fips;ipv6;ustack")
nostrc_describe_test(FipsdUstackBackpressureTimerTest OWNER fipsd TARGETS fipsd_ustack_backpressure_timer_test)

fipsd_unit_test(fipsd_ustack_backpressure_test test_ustack_backpressure.c)
target_link_libraries(fipsd_ustack_backpressure_test PRIVATE Threads::Threads)
add_dependencies(fipsd_tests fipsd_ustack_backpressure_test)
add_test(NAME FipsdUstackBackpressureTest COMMAND fipsd_ustack_backpressure_test)
set_tests_properties(FipsdUstackBackpressureTest PROPERTIES TIMEOUT 300
  LABELS "fips;ipv6;node;ustack" ENVIRONMENT "FIPSD_WORKERS=2")
# Loss recovery (nostrc-o2xea): NewReno partial ACKs repair a window that
# lost several segments without an RTO.
fipsd_unit_test(fipsd_ustack_loss_test test_ustack_loss.c)
target_link_libraries(fipsd_ustack_loss_test PRIVATE Threads::Threads)
add_dependencies(fipsd_tests fipsd_ustack_loss_test)
add_test(NAME FipsdUstackLossRecoveryTest COMMAND fipsd_ustack_loss_test)
set_tests_properties(FipsdUstackLossRecoveryTest PROPERTIES TIMEOUT 300
  LABELS "fips;ipv6;node;ustack" ENVIRONMENT "FIPSD_WORKERS=2")
# The stack's throughput and retransmissions (nostrc-n64iq.12): a tool, not a
# test; build fipsd_ustack_perf on demand.
fipsd_unit_test(fipsd_ustack_perf perf_ustack.c)
target_link_libraries(fipsd_ustack_perf PRIVATE Threads::Threads)
set_target_properties(fipsd_ustack_perf PROPERTIES EXCLUDE_FROM_ALL TRUE)
if(NOT WIN32)
  option(FIPSD_USTACK_PERF_COUNT_ALLOC "Count bridge and lwIP allocations in fipsd_ustack_perf" ON)
  if(FIPSD_USTACK_PERF_COUNT_ALLOC)
    # Replace just these archive members in the benchmark executable. The
    # daemon, libfipsnode and other tests still link the original objects.
    add_library(fipsd_ustack_perf_bridge OBJECT EXCLUDE_FROM_ALL
      ../src/ustack/stack.c ../src/ustack/stream.c)
    target_link_libraries(fipsd_ustack_perf_bridge PRIVATE fipsd_lib fipsd_lwip)
    set_target_properties(fipsd_ustack_perf_bridge PROPERTIES
      C_STANDARD 11 C_STANDARD_REQUIRED YES C_EXTENSIONS NO)
    apply_warnings(fipsd_ustack_perf_bridge)
    target_compile_definitions(fipsd_ustack_perf_bridge PRIVATE
      malloc=perf_bridge_malloc calloc=perf_bridge_calloc)

    add_library(fipsd_ustack_perf_lwip_mem OBJECT EXCLUDE_FROM_ALL
      ../../third_party/lwip/src/core/mem.c)
    target_link_libraries(fipsd_ustack_perf_lwip_mem PRIVATE fipsd_lwip)
    set_target_properties(fipsd_ustack_perf_lwip_mem PROPERTIES
      C_STANDARD 11 C_EXTENSIONS YES POSITION_INDEPENDENT_CODE ON)
    target_compile_options(fipsd_ustack_perf_lwip_mem PRIVATE -w -fno-common)
    target_compile_definitions(fipsd_ustack_perf_lwip_mem PRIVATE malloc=perf_lwip_malloc)
    target_sources(fipsd_ustack_perf PRIVATE $<TARGET_OBJECTS:fipsd_ustack_perf_bridge>
      $<TARGET_OBJECTS:fipsd_ustack_perf_lwip_mem>)
    target_compile_definitions(fipsd_ustack_perf PRIVATE FIPSD_USTACK_PERF_COUNT_ALLOC=1)
  endif()
endif()
# RFC 6528 initial sequence numbers (nostrc-nkmdx): the hook's clock and key,
# and the SYNs lwIP sends.
fipsd_unit_test(fipsd_ustack_isn_test test_ustack_isn.c)
target_link_libraries(fipsd_ustack_isn_test PRIVATE Threads::Threads)
target_include_directories(fipsd_ustack_isn_test PRIVATE "${CMAKE_CURRENT_LIST_DIR}/../lwip/port")
add_dependencies(fipsd_tests fipsd_ustack_isn_test)
add_test(NAME FipsdUstackIsnTest COMMAND fipsd_ustack_isn_test)
set_tests_properties(FipsdUstackIsnTest PROPERTIES TIMEOUT 300
  LABELS "fips;ipv6;node;ustack" ENVIRONMENT "FIPSD_WORKERS=2")

fipsd_unit_test(fipsd_ustack_reorder_test test_ustack_reorder.c)
target_link_libraries(fipsd_ustack_reorder_test PRIVATE Threads::Threads)
add_dependencies(fipsd_tests fipsd_ustack_reorder_test)
add_test(NAME FipsdUstackReorderTest COMMAND fipsd_ustack_reorder_test)
set_tests_properties(FipsdUstackReorderTest PROPERTIES TIMEOUT 300
  LABELS "fips;ipv6;node;ustack" ENVIRONMENT "FIPSD_WORKERS=2")
# Loss recovery in the tail a connection leaves queued at close (nostrc-gvvki).
fipsd_unit_test(fipsd_ustack_orphan_loss_test test_ustack_orphan_loss.c)
target_link_libraries(fipsd_ustack_orphan_loss_test PRIVATE Threads::Threads)
add_dependencies(fipsd_tests fipsd_ustack_orphan_loss_test)
add_test(NAME FipsdUstackOrphanLossTest COMMAND fipsd_ustack_orphan_loss_test)
set_tests_properties(FipsdUstackOrphanLossTest PROPERTIES TIMEOUT 300
  LABELS "fips;ipv6;node;ustack" ENVIRONMENT "FIPSD_WORKERS=2")
# A FIN lwIP could not queue goes at the stream's end, not on a waiting
# retransmission (nostrc-46i2p).
fipsd_unit_test(fipsd_ustack_pending_fin_test test_ustack_pending_fin.c)
target_link_libraries(fipsd_ustack_pending_fin_test PRIVATE Threads::Threads)
add_dependencies(fipsd_tests fipsd_ustack_pending_fin_test)
add_test(NAME FipsdUstackPendingFinTest COMMAND fipsd_ustack_pending_fin_test)
set_tests_properties(FipsdUstackPendingFinTest PROPERTIES TIMEOUT 300
  LABELS "fips;ipv6;node;ustack" ENVIRONMENT "FIPSD_WORKERS=2")
# A lost retransmission and a lost tail are resent before the RTO (RACK-TLP,
# nostrc-w4ktp).
fipsd_unit_test(fipsd_ustack_rack_tlp_test test_ustack_rack_tlp.c)
target_link_libraries(fipsd_ustack_rack_tlp_test PRIVATE Threads::Threads)
add_dependencies(fipsd_tests fipsd_ustack_rack_tlp_test)
add_test(NAME FipsdUstackRackTlpTest COMMAND fipsd_ustack_rack_tlp_test)
set_tests_properties(FipsdUstackRackTlpTest PROPERTIES TIMEOUT 300
  LABELS "fips;ipv6;node;ustack" ENVIRONMENT "FIPSD_WORKERS=2")
# A connect outlasts a path that comes up late: the SYN backs off as a
# kernel's does (nostrc-zfm86).
fipsd_unit_test(fipsd_ustack_syn_backoff_test test_ustack_syn_backoff.c)
target_link_libraries(fipsd_ustack_syn_backoff_test PRIVATE fipsd_lwip)
target_link_libraries(fipsd_ustack_syn_backoff_test PRIVATE Threads::Threads)
add_dependencies(fipsd_tests fipsd_ustack_syn_backoff_test)
add_test(NAME FipsdUstackSynBackoffTest COMMAND fipsd_ustack_syn_backoff_test)
set_tests_properties(FipsdUstackSynBackoffTest PROPERTIES TIMEOUT 300
  LABELS "fips;ipv6;node;ustack" ENVIRONMENT "FIPSD_WORKERS=2")
# A graceful stop holds for bytes pump up has taken off the descriptor and
# not yet posted (nostrc-ip5iq): a seam pauses the pump and the quiesce check.
foreach(_variant IN ITEMS "" LoopbackTcp)
  set(_args inflight)
  if(_variant)
    list(APPEND _args tcp)
  endif()
  add_test(NAME FipsdUstackStopInflight${_variant}Test COMMAND fipsd_ustack_stop_test ${_args})
  set_tests_properties(FipsdUstackStopInflight${_variant}Test PROPERTIES
    TIMEOUT 300 LABELS "fips;ipv6;node;ustack" ENVIRONMENT "FIPSD_WORKERS=2")
endforeach()
# An ACK already queued in a pipe reaches lwIP before its timers, whatever
# case the stack fiber's wait chose (nostrc-73694).
fipsd_unit_test(fipsd_ustack_queued_ack_test test_ustack_queued_ack.c)
target_link_libraries(fipsd_ustack_queued_ack_test PRIVATE Threads::Threads)
add_dependencies(fipsd_tests fipsd_ustack_queued_ack_test)
add_test(NAME FipsdUstackQueuedAckTest COMMAND fipsd_ustack_queued_ack_test)
set_tests_properties(FipsdUstackQueuedAckTest PROPERTIES TIMEOUT 300
  LABELS "fips;ipv6;node;ustack" ENVIRONMENT "FIPSD_WORKERS=2")
# A graceful stop that races an application's half-close sends the FIN, not a
# reset (nostrc-7axc8): a seam holds pump up on the end of stream it peeked.
# On loopback TCP pairs, bytes still in the application end's send buffer
# hold the quiesce too (skipped where nothing can hold a send: Windows).
foreach(_variant IN ITEMS "" LoopbackTcp)
  set(_args halfclose)
  if(_variant)
    list(APPEND _args tcp)
  endif()
  add_test(NAME FipsdUstackStopHalfClose${_variant}Test COMMAND fipsd_ustack_stop_test ${_args})
  set_tests_properties(FipsdUstackStopHalfClose${_variant}Test PROPERTIES
    TIMEOUT 300 LABELS "fips;ipv6;node;ustack" ENVIRONMENT "FIPSD_WORKERS=2")
endforeach()
add_test(NAME FipsdUstackStopUnsentLoopbackTcpTest COMMAND fipsd_ustack_stop_test unsent tcp)
set_tests_properties(FipsdUstackStopUnsentLoopbackTcpTest PROPERTIES
  TIMEOUT 300 LABELS "fips;ipv6;node;ustack" ENVIRONMENT "FIPSD_WORKERS=2")
# ACKs later than the tail loss probe's floor raise SRTT, and the needless
# probes stop (nostrc-99vl0).
fipsd_unit_test(fipsd_ustack_late_acks_test test_ustack_late_acks.c)
target_link_libraries(fipsd_ustack_late_acks_test PRIVATE Threads::Threads)
add_dependencies(fipsd_tests fipsd_ustack_late_acks_test)
add_test(NAME FipsdUstackLateAckTest COMMAND fipsd_ustack_late_acks_test)
set_tests_properties(FipsdUstackLateAckTest PROPERTIES TIMEOUT 300
  LABELS "fips;ipv6;node;ustack" ENVIRONMENT "FIPSD_WORKERS=2")
if(NOT WIN32) # Winsock SOCKETs are not POSIX file descriptors.
  add_test(NAME FipsdUstackStopDupCloseTest COMMAND fipsd_ustack_stop_test dup-close tcp)
  set_tests_properties(FipsdUstackStopDupCloseTest PROPERTIES
    TIMEOUT 300 LABELS "fips;ipv6;node;ustack" ENVIRONMENT "FIPSD_WORKERS=2")
  include(${CMAKE_CURRENT_LIST_DIR}/ustack_queue_perf.cmake)
endif()
