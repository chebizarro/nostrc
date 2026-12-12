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
set_tests_properties(FipsdUstackTest FipsdUstackLoopbackTcpTest FipsdUstackAssemblyTest PROPERTIES TIMEOUT 300
  LABELS "fips;ipv6;node;ustack" ENVIRONMENT "FIPSD_WORKERS=2")
