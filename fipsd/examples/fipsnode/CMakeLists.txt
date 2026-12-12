# fipsnode-exchange, built outside the nostrc tree against an installed
# libfipsnode, through pkg-config only:
#
#   cmake -S . -B build                          # libfipsnode.pc: the shared library
#   cmake -S . -B build -DFIPSNODE_STATIC=ON     # libfipsnode-static.pc: the static archive
#   cmake --build build
#
# Point PKG_CONFIG_PATH at <prefix>/lib/pkgconfig when libfipsnode is not
# installed where pkg-config already looks.
cmake_minimum_required(VERSION 3.16)
project(fipsnode_exchange LANGUAGES C)
option(FIPSNODE_STATIC "Link libfipsnode's static archive (libfipsnode-static.pc)" OFF)
find_package(PkgConfig REQUIRED)
if(FIPSNODE_STATIC)
  pkg_check_modules(FIPSNODE REQUIRED IMPORTED_TARGET libfipsnode-static)
else()
  pkg_check_modules(FIPSNODE REQUIRED IMPORTED_TARGET libfipsnode)
endif()
add_executable(fipsnode-exchange exchange.c)
set_target_properties(fipsnode-exchange PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED YES C_EXTENSIONS NO)
target_link_libraries(fipsnode-exchange PRIVATE PkgConfig::FIPSNODE)
