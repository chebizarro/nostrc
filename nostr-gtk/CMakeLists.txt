# nostr-gtk/CMakeLists.txt — CMake build for the nostr-gtk-1.0 widget library
#
# Builds libnostr-gtk-1.0 (GTK4/libadwaita widgets on top of nostr-gobject).
# Optionally generates GIR/typelib, installs headers, pkg-config, and GResource.
#
# SPDX-License-Identifier: GPL-3.0-or-later

include(GNUInstallDirs)
get_filename_component(_nostrc_cmake_dir "${CMAKE_CURRENT_LIST_DIR}/../cmake" ABSOLUTE)
include("${_nostrc_cmake_dir}/NostrcConfigureProvenance.cmake")

if(NOT COMMAND declare_component_version)
  include("${CMAKE_CURRENT_LIST_DIR}/../cmake/VersionHelpers.cmake")
endif()
option(ENABLE_COMPONENT_VERSIONING "Enable generated component version headers" ON)

# ── Version metadata ─────────────────────────────────────────────────
set(NOSTR_GTK_MAJOR_VERSION 2)
set(NOSTR_GTK_MINOR_VERSION 0)
set(NOSTR_GTK_MICRO_VERSION 2)
declare_component_version(NOSTR_GTK
  ${NOSTR_GTK_MAJOR_VERSION}
  ${NOSTR_GTK_MINOR_VERSION}
  ${NOSTR_GTK_MICRO_VERSION})

# ── Project root ─────────────────────────────────────────────────────
get_filename_component(PROJECT_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/.." ABSOLUTE)

# ── Find dependencies ────────────────────────────────────────────────
# The root build already provides nostr-gobject as a sibling target. Standalone
# consumers must resolve a compatible installed CMake package instead.
if(TARGET nostr_gobject)
  if(NOT DEFINED NOSTR_GOBJECT_VERSION OR
      NOSTR_GOBJECT_VERSION VERSION_LESS "1.0.0")
    message(FATAL_ERROR
      "nostr-gtk requires NOSTR_GOBJECT >= 1.0.0 (found ${NOSTR_GOBJECT_VERSION})")
  endif()
else()
  find_package(NOSTR_GOBJECT 1.0.0 REQUIRED CONFIG)
endif()

find_package(PkgConfig REQUIRED)
pkg_check_modules(GTK4     REQUIRED IMPORTED_TARGET gtk4>=4.6)
pkg_check_modules(ADW      REQUIRED IMPORTED_TARGET libadwaita-1>=1.2)
pkg_check_modules(GLIB2    REQUIRED IMPORTED_TARGET glib-2.0>=2.70)
pkg_check_modules(GOBJECT2 REQUIRED IMPORTED_TARGET gobject-2.0>=2.70)
pkg_check_modules(GIO2     REQUIRED IMPORTED_TARGET gio-2.0>=2.70)
pkg_check_modules(JSON_GLIB REQUIRED IMPORTED_TARGET json-glib-1.0)
pkg_check_modules(SOUP3    QUIET    IMPORTED_TARGET libsoup-3.0)
# Shared Open Graph <head> parser (gn-og-metadata.c, nostrc-8xfib.3).
pkg_check_modules(NOSTR_GTK_LIBXML2 REQUIRED IMPORTED_TARGET libxml-2.0)

# ── Version header (configure from template) ─────────────────────────
set(NOSTR_GTK_PUBLIC_VERSION_HEADER
  "${CMAKE_CURRENT_BINARY_DIR}/nostr-gtk-version.h")
configure_file(
  ${CMAKE_CURRENT_SOURCE_DIR}/include/nostr-gtk-1.0/nostr-gtk-version.h.in
  ${NOSTR_GTK_PUBLIC_VERSION_HEADER}
  @ONLY)
nostrc_record_configure_output("${CMAKE_CURRENT_LIST_FILE}"
  "${CMAKE_CURRENT_SOURCE_DIR}/include/nostr-gtk-1.0/nostr-gtk-version.h.in"
  "${NOSTR_GTK_PUBLIC_VERSION_HEADER}")

# ── Blueprint compilation ────────────────────────────────────────────
set(NOSTR_GTK_BLUEPRINT_SOURCES
  ${CMAKE_CURRENT_SOURCE_DIR}/data/ui/gnostr-composer.blp
  ${CMAKE_CURRENT_SOURCE_DIR}/data/ui/widgets/gnostr-timeline-view.blp
)

# ── GResource compilation ────────────────────────────────────────────
include("${PROJECT_ROOT}/cmake/NostrcGtkResources.cmake")
nostrc_compile_blueprint_resources(GRESOURCE_C
  "${CMAKE_CURRENT_SOURCE_DIR}/data/nostr-gtk.gresource.xml"
  "${CMAKE_CURRENT_BINARY_DIR}/nostr-gtk-resources.c"
  nostr_gtk_blueprints ${NOSTR_GTK_BLUEPRINT_SOURCES})

# ── Source files ─────────────────────────────────────────────────────
# Standalone core: must compile and link without any apps/gnostr header or
# symbol. nostr_gtk_init() lives here, so a consumer that only uses these
# widgets can initialise the library without Gnostr. The note card row,
# thread view, profile pane and note embed depend on Gnostr app services and
# are owned by apps/gnostr (docs/TIMELINE_LIBRARY_APP_BOUNDARY.md).
set(NOSTR_GTK_CORE_SOURCES
  src/nostr-gtk-init.c
  src/gnostr-composer.c
  src/gnostr-card-visibility-policy.c
  src/gn-timeline-tabs.c
  src/gnostr-timeline-view.c
  src/gnostr-nip05.c
)

set(NOSTR_GTK_SOURCES
  ${NOSTR_GTK_CORE_SOURCES}
  ${GRESOURCE_C}
)

# NIP-34 issue reporting shared by gnostr and Groundhog (nostrc-8xfib.5).
set(NOSTR_GTK_ISSUE_HEADERS
  include/nostr-gtk-1.0/gn-nip34-issue.h
  include/nostr-gtk-1.0/gn-nip34-issue-iface.h
  include/nostr-gtk-1.0/gn-nip34-issue-view.h
)
set(NOSTR_GTK_ISSUE_MODEL_SOURCES
  src/gn-nip34-issue.c
  src/gn-nip34-issue-iface.c
  src/gn-portable-i18n.c
)

set(NOSTR_GTK_HEADERS
  include/nostr-gtk-1.0/nostr-gtk.h
  include/nostr-gtk-1.0/gnostr-composer.h
  include/nostr-gtk-1.0/gnostr-card-visibility-policy.h
  include/nostr-gtk-1.0/gn-timeline-tabs.h
  include/nostr-gtk-1.0/gnostr-timeline-view.h
  include/nostr-gtk-1.0/content_renderer.h
  include/nostr-gtk-1.0/nostr-gtk-error.h
  include/nostr-gtk-1.0/gnostr-nip05.h
  include/nostr-gtk-1.0/gn-markdown.h
  include/nostr-gtk-1.0/gn-markdown-pango.h
  include/nostr-gtk-1.0/gn-nostr-reference.h
  include/nostr-gtk-1.0/gn-nostr-reference-resolver.h
  include/nostr-gtk-1.0/gn-nostr-reference-card.h
  include/nostr-gtk-1.0/gn-og-preview-card.h
  include/nostr-gtk-1.0/gn-og-preview.h
  include/nostr-gtk-1.0/gn-media-viewer.h
  include/nostr-gtk-1.0/gn-animated-image.h
  include/nostr-gtk-1.0/gn-media-source.h
  include/nostr-gtk-1.0/gn-media-decode.h
  include/nostr-gtk-1.0/gn-video-player.h
  include/nostr-gtk-1.0/gn-nip34-issue-fields.h
  ${NOSTR_GTK_ISSUE_HEADERS}
  include/nostr-gtk-1.0/gn-portable-i18n.h
)

set(NOSTR_GTK_PORTABLE_HEADERS
  include/nostr-gtk-1.0/content_renderer.h
  include/nostr-gtk-1.0/nostr-gtk-error.h
  include/nostr-gtk-1.0/gn-markdown.h
  include/nostr-gtk-1.0/gn-markdown-pango.h
  include/nostr-gtk-1.0/gn-nostr-reference.h
  include/nostr-gtk-1.0/gn-nostr-reference-resolver.h
  include/nostr-gtk-1.0/gn-nostr-reference-card.h
  include/nostr-gtk-1.0/gn-og-preview-card.h
  include/nostr-gtk-1.0/gn-og-preview.h
  include/nostr-gtk-1.0/gn-media-viewer.h
  include/nostr-gtk-1.0/gn-animated-image.h
  include/nostr-gtk-1.0/gn-media-source.h
  include/nostr-gtk-1.0/gn-media-decode.h
  include/nostr-gtk-1.0/gn-video-player.h
  include/nostr-gtk-1.0/gn-nip34-issue-fields.h
  ${NOSTR_GTK_ISSUE_HEADERS}
  include/nostr-gtk-1.0/gn-portable-i18n.h
)

set(NOSTR_GTK_PORTABLE_SOURCES
  src/gn-markdown.c
  src/gn-markdown-pango.c
  src/gn-nostr-reference.c
  src/gn-nostr-reference-resolver.c
  src/gn-nostr-reference-card.c
  src/gn-og-preview-card.c
  src/gn-og-metadata.c
  src/gn-og-preview-provider.c
  src/gn-media-viewer.c
  src/gn-animated-image.c
  src/gn-media-source.c
  src/gn-media-decode.c
  src/gn-video-player.c
  src/gn-nip34-issue-fields.c
  src/gn-nip34-issue-view.c
)

# nostrc-gofet.10: portable widgets translate through their own "nostr-gtk"
# domain (gn-portable-i18n.h), bound lazily to the install locale directory.
include(${CMAKE_SOURCE_DIR}/cmake/NostrcGettext.cmake)
nostrc_gettext(DOMAIN nostr-gtk INSTALL
  PODIR ${CMAKE_CURRENT_SOURCE_DIR}/po
  SOURCE_ROOT ${CMAKE_CURRENT_SOURCE_DIR})

# ── Shared content parser component ─────────────────────────────────
# Kept as an object library so lightweight model/tests can consume the parser
# without linking GTK. Its objects are owned by the installed portable target.
add_library(gn_content_parser OBJECT
  src/content_renderer.c
  src/nostr-gtk-error.c)
target_include_directories(gn_content_parser
  BEFORE PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
  PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include/nostr-gtk-1.0
    ${CMAKE_SOURCE_DIR}/third_party/nostrdb/src
    ${CMAKE_SOURCE_DIR}/third_party/nostrdb/ccan)
target_link_libraries(gn_content_parser
  PUBLIC
    PkgConfig::GLIB2
    nostr_gobject
    PkgConfig::JSON_GLIB)
set_target_properties(gn_content_parser PROPERTIES POSITION_INDEPENDENT_CODE ON)
apply_sanitizers(gn_content_parser)

# Standalone builds link installed libraries; the in-tree helper (root
# CMakeLists.txt) only changes how sibling archives are linked.
if(NOT COMMAND nostrc_link_archives)
  function(nostrc_link_archives target scope)
    target_link_libraries(${target} ${scope} ${ARGN})
  endfunction()
endif()

# ── NIP-34 issue model (nostrc-8xfib.5) ─────────────────────────────
# GTK-free object library: the bounded draft builder, target parsing and the
# injected service interfaces, so the model tests need no display.
if(NOT TARGET nip34)
  add_subdirectory(${CMAKE_SOURCE_DIR}/nips/nip34 ${CMAKE_BINARY_DIR}/nips/nip34 EXCLUDE_FROM_ALL)
endif()
add_library(gn_issue_model OBJECT ${NOSTR_GTK_ISSUE_MODEL_SOURCES})
target_include_directories(gn_issue_model
  BEFORE PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>)
target_link_libraries(gn_issue_model PUBLIC PkgConfig::GLIB2 PkgConfig::GOBJECT2 PkgConfig::GIO2)
nostrc_link_archives(gn_issue_model PUBLIC nip34)
target_compile_definitions(gn_issue_model PRIVATE
  NOSTR_GTK_LOCALEDIR="${CMAKE_INSTALL_FULL_LOCALEDIR}")
set_target_properties(gn_issue_model PROPERTIES POSITION_INDEPENDENT_CODE ON)
apply_sanitizers(gn_issue_model)

# ── Portable library target ─────────────────────────────────────────
add_library(nostr_gtk_portable SHARED ${NOSTR_GTK_PORTABLE_SOURCES}
  $<TARGET_OBJECTS:gn_content_parser> $<TARGET_OBJECTS:gn_issue_model>)
include("${CMAKE_CURRENT_LIST_DIR}/../cmake/NostrcVisibility.cmake")
nostrc_library_visibility(nostr_gtk_portable NOSTR_GTK_PORTABLE_API
  nostr-gtk-portable-export.h "${CMAKE_INSTALL_INCLUDEDIR}/nostr-gtk-1.0")
# These objects belong to the portable DSO, including on DLL platforms.
foreach(_objects gn_content_parser gn_issue_model)
  set_target_properties(${_objects} PROPERTIES C_VISIBILITY_PRESET hidden)
  target_include_directories(${_objects} PUBLIC "${CMAKE_CURRENT_BINARY_DIR}/include")
  target_compile_definitions(${_objects} PRIVATE nostr_gtk_portable_EXPORTS)
endforeach()
set_target_properties(nostr_gtk_portable PROPERTIES
  OUTPUT_NAME nostr-gtk-portable-1.0
  VERSION ${NOSTR_GTK_VERSION}
  SOVERSION ${NOSTR_GTK_MAJOR_VERSION})
target_include_directories(nostr_gtk_portable PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
  PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include/nostr-gtk-1.0)
# On ELF a static nostr-gobject belongs to the executable, as under
# NOSTRC_ARCHIVES_FROM_EXECUTABLE: a hidden embedded copy would register its
# GTypes twice, and the NIP codecs below would embed a private libnostr. The
# DSO then binds them from its executable, like libnostr-json. ld64 and DLLs
# need the embedded copies, as in the root policy.
get_target_property(_portable_gobject_type nostr_gobject TYPE)
set(_portable_exe_owned_gobject OFF)
if(_portable_gobject_type STREQUAL "STATIC_LIBRARY" AND NOT APPLE AND NOT WIN32)
  set(_portable_exe_owned_gobject ON)
  set_property(TARGET nostr_gtk_portable PROPERTY NOSTRC_ARCHIVES_FROM_EXECUTABLE ON)
endif()
target_link_libraries(nostr_gtk_portable PUBLIC
  PkgConfig::GTK4 PkgConfig::ADW PkgConfig::GLIB2
  PkgConfig::GOBJECT2 PkgConfig::GIO2
  PRIVATE PkgConfig::JSON_GLIB PkgConfig::NOSTR_GTK_LIBXML2)
if(_portable_exe_owned_gobject)
  nostrc_link_archives(nostr_gtk_portable PRIVATE nostr_gobject)
else()
  # A shared nostr-gobject (Groundhog) stays a real DT_NEEDED dependency.
  target_link_libraries(nostr_gtk_portable PRIVATE nostr_gobject)
endif()
# nip19 (and, through nostr_gobject, libnostr) are static archives its
# executable already holds; see NOSTRC_ARCHIVES_FROM_EXECUTABLE.
nostrc_link_archives(nostr_gtk_portable PRIVATE nip19 nip34)
if(NOSTRC_ARCHIVES_FROM_EXECUTABLE OR _portable_exe_owned_gobject)
  # A private dependency of a shared library is not on its consumers' link;
  # an executable that links only this library still has to supply the
  # archives both shared libraries leave undefined.
  nostrc_link_archives(nostr_gtk_portable INTERFACE nip19 nip34
    "$<LINK_ONLY:nostr_gobject>")
endif()
target_compile_definitions(nostr_gtk_portable PRIVATE
  NOSTR_GTK_LOCALEDIR="${CMAKE_INSTALL_FULL_LOCALEDIR}"
  GDK_VERSION_MIN_REQUIRED=GDK_VERSION_4_6
  GDK_VERSION_MAX_ALLOWED=GDK_VERSION_4_6
  GTK_VERSION_MIN_REQUIRED=GDK_VERSION_4_6
  GTK_VERSION_MAX_ALLOWED=GDK_VERSION_4_6)
apply_sanitizers(nostr_gtk_portable)
add_library(NostrGtk::Portable ALIAS nostr_gtk_portable)
if (TARGET nostr-gtk-i18n)
  add_dependencies(nostr_gtk_portable nostr-gtk-i18n)
endif()

# ── Legacy library target ───────────────────────────────────────────
add_library(nostr_gtk ${NOSTR_GTK_SOURCES})
nostrc_library_visibility(nostr_gtk NOSTR_GTK_API
  nostr-gtk-export.h "${CMAKE_INSTALL_INCLUDEDIR}/nostr-gtk-1.0")
target_link_libraries(nostr_gtk PUBLIC nostr_gtk_portable)

set(nostr_gtk_VERSION "${NOSTR_GTK_VERSION}")
set_target_properties(nostr_gtk PROPERTIES
  OUTPUT_NAME nostr-gtk-1.0
  SOVERSION   ${NOSTR_GTK_MAJOR_VERSION}
  COMPONENT_VERSION_HEADER "${NOSTR_GTK_PUBLIC_VERSION_HEADER}"
  COMPONENT_VERSION_HEADER_DIR "${CMAKE_CURRENT_BINARY_DIR}"
  COMPONENT_VERSION_HEADER_INSTALL_DIR
    "${CMAKE_INSTALL_INCLUDEDIR}/nostr-gtk-1.0"
)
apply_versioning(nostr_gtk)

target_include_directories(nostr_gtk
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<BUILD_INTERFACE:${CMAKE_CURRENT_BINARY_DIR}>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
  PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include/nostr-gtk-1.0
    ${CMAKE_SOURCE_DIR}/libnostr/include
    ${CMAKE_SOURCE_DIR}/libgo/include
    # nostrdb headers (required by storage_ndb in profile pane)
    ${CMAKE_SOURCE_DIR}/third_party/nostrdb/src
    ${CMAKE_SOURCE_DIR}/third_party/nostrdb/ccan
    # NIP implementations used by profile pane
    ${CMAKE_SOURCE_DIR}/nips/nip19/include
    ${CMAKE_SOURCE_DIR}/nips/nip10/include
    ${CMAKE_SOURCE_DIR}/nips/nip25/include
    # Generated config header (from libnostr)
    ${CMAKE_BINARY_DIR}/libnostr/generated
)


# Public dependencies (propagated to consumers)
target_link_libraries(nostr_gtk
  PUBLIC
    PkgConfig::GTK4
    PkgConfig::ADW
    PkgConfig::GLIB2
    PkgConfig::GOBJECT2
    PkgConfig::GIO2
)

# Private dependencies (implementation only)
target_link_libraries(nostr_gtk
  PRIVATE
    nostr_gobject
    PkgConfig::JSON_GLIB
)

# Optional: libsoup for async image loading
if(SOUP3_FOUND)
  target_link_libraries(nostr_gtk PRIVATE PkgConfig::SOUP3)
  target_compile_definitions(nostr_gtk PRIVATE HAVE_SOUP3=1)
endif()

# The library never resolves symbols from its consumers (nostrc-a67o0): a
# shared ELF build must link complete. (Mach-O and DLL links already fail on
# undefined references.)
get_target_property(_nostr_gtk_type nostr_gtk TYPE)
if(_nostr_gtk_type STREQUAL "SHARED_LIBRARY" AND NOT APPLE AND NOT WIN32)
  target_link_options(nostr_gtk PRIVATE "LINKER:--no-undefined")
endif()

# Inherit sanitizer flags from root CMakeLists.txt
apply_sanitizers(nostr_gtk)

# Ensure blueprints are compiled before the library
if(BLUEPRINT_COMPILER)
  add_dependencies(nostr_gtk nostr_gtk_blueprints)
endif()

# ── GObject Introspection ────────────────────────────────────────────
option(NOSTR_GTK_ENABLE_GIR "Generate GNostrGtk-1.0 GIR and typelib" OFF)

if(NOSTR_GTK_ENABLE_GIR)
  find_program(G_IR_SCANNER  g-ir-scanner)
  find_program(G_IR_COMPILER g-ir-compiler)

  if(G_IR_SCANNER AND G_IR_COMPILER)
    get_target_property(_gtk_type nostr_gtk TYPE)
    if(_gtk_type STREQUAL "STATIC_LIBRARY")
      # A typelib needs a loadable library: wrap the static legacy archive.
      # nostr-gobject is not embedded again: the wrapper binds to the library
      # GNostr-1.0 loads, so a GI process keeps one nostr-gobject GType
      # registry (and the portable DSO's executable-owned references resolve
      # against it).
      if(TARGET nostr_gobject_shared)
        set(_gir_gobject nostr_gobject_shared)
      else()
        set(_gir_gobject nostr_gobject)
      endif()
      set(_gir_wrapper_dir "${CMAKE_CURRENT_BINARY_DIR}/gir_wrappers")
      file(MAKE_DIRECTORY ${_gir_wrapper_dir})
      file(WRITE "${_gir_wrapper_dir}/dummy.c"
           "/* GIR shared wrapper */\nint _nostr_gtk_gir_dummy(void){return 0;}\n")
      add_library(nostr_gtk_shared SHARED "${_gir_wrapper_dir}/dummy.c")
      add_dependencies(nostr_gtk_shared nostr_gtk)
      target_link_libraries(nostr_gtk_shared PRIVATE
        ${_gir_gobject} nostr_gtk_portable
        PkgConfig::GTK4 PkgConfig::ADW PkgConfig::GLIB2 PkgConfig::GOBJECT2
        PkgConfig::GIO2 PkgConfig::JSON_GLIB)
      if(SOUP3_FOUND)
        target_link_libraries(nostr_gtk_shared PRIVATE PkgConfig::SOUP3)
      endif()
      if(APPLE)
        target_link_options(nostr_gtk_shared PRIVATE
          "-Wl,-force_load,$<TARGET_FILE:nostr_gtk>")
      elseif(NOT WIN32)
        target_link_options(nostr_gtk_shared PRIVATE
          -Wl,--whole-archive $<TARGET_FILE:nostr_gtk> -Wl,--no-whole-archive
          "LINKER:--no-undefined")
      endif()
      set(_gir_lib_dep nostr_gtk_shared)
    else()
      set(_gir_lib_dep nostr_gtk)
    endif()

    set(_gir_input "")
    foreach(_hdr ${NOSTR_GTK_HEADERS})
      list(APPEND _gir_input "${CMAKE_CURRENT_SOURCE_DIR}/${_hdr}")
    endforeach()
    foreach(_src ${NOSTR_GTK_SOURCES} ${NOSTR_GTK_PORTABLE_SOURCES})
      # Skip generated files (absolute paths)
      if(NOT IS_ABSOLUTE "${_src}")
        list(APPEND _gir_input "${CMAKE_CURRENT_SOURCE_DIR}/${_src}")
      endif()
    endforeach()

    set(_gir_dir  "${CMAKE_CURRENT_BINARY_DIR}/gir")
    set(_gir_file "${_gir_dir}/GNostrGtk-1.0.gir")
    set(_typelib  "${_gir_dir}/GNostrGtk-1.0.typelib")
    # The scanned sources span both DSOs; name them by their file base names
    # (OUTPUT_NAME), not their CMake target names.
    set(_gir_library_dirs
      "$<TARGET_FILE_DIR:${_gir_lib_dep}>:$<TARGET_FILE_DIR:nostr_gtk_portable>:$<TARGET_FILE_DIR:nostr_gobject>")
    # Preprocess the headers as their consumers do: the generated export
    # headers and every include directory the legacy target compiles with.
    set(_gir_cppflags
      "-I$<JOIN:$<FILTER:$<TARGET_PROPERTY:nostr_gtk,INCLUDE_DIRECTORIES>,EXCLUDE,^$>,$<SEMICOLON>-I>")
    if(_gtk_type STREQUAL "STATIC_LIBRARY")
      list(APPEND _gir_cppflags -DNOSTR_GTK_STATIC_DEFINE)
    endif()

    # Under NOSTRC_ARCHIVES_FROM_EXECUTABLE the scanner's temporary executable
    # supplies the core the shared DSOs leave to their executable, as every
    # executable consumer does: nostr-gobject's CMake-owned build-tree link
    # contract (as for GNostr-1.0), plus the NIP-34 archive the portable
    # library itself leaves to its executable.
    set(_gir_contract_args "")
    set(_gir_contract_dep "")
    if(NOSTRC_ARCHIVES_FROM_EXECUTABLE)
      get_directory_property(_gir_gobject_contract
        DIRECTORY "${PROJECT_ROOT}/nostr-gobject" DEFINITION _gobject_build_pc)
      if(NOT _gir_gobject_contract OR NOT TARGET nostr-gobject-build-tree-pc)
        message(FATAL_ERROR "GNostrGtk GIR needs nostr-gobject's build-tree link contract")
      endif()
      set(_gir_contract_args
        --pkg "${_gir_gobject_contract}"
        --pkg-export nostr-gtk-1.0
        --extra-library $<TARGET_FILE_BASE_NAME:nip34>
        --library-path $<TARGET_FILE_DIR:nip34>)
      set(_gir_contract_dep nostr-gobject-build-tree-pc nip34)
    endif()

    add_custom_command(
      OUTPUT ${_gir_file} ${_typelib}
      COMMAND ${CMAKE_COMMAND} -E make_directory ${_gir_dir}
      COMMAND ${CMAKE_COMMAND} -E env
        GI_SCANNER_DISABLE_CACHE=1
        "LD_LIBRARY_PATH=${_gir_library_dirs}:$ENV{LD_LIBRARY_PATH}"
        "DYLD_FALLBACK_LIBRARY_PATH=${_gir_library_dirs}:$ENV{DYLD_FALLBACK_LIBRARY_PATH}"
        ${G_IR_SCANNER}
          --namespace=GNostrGtk
          --nsversion=1.0
          --symbol-prefix=nostr_gtk
          --identifier-prefix=NostrGtk
          --warn-all
          ${_gir_contract_args}
          --library $<TARGET_FILE_BASE_NAME:${_gir_lib_dep}>
          --library $<TARGET_FILE_BASE_NAME:nostr_gtk_portable>
          --library-path $<TARGET_FILE_DIR:${_gir_lib_dep}>
          --library-path $<TARGET_FILE_DIR:nostr_gtk_portable>
          --pkg glib-2.0 --pkg gobject-2.0 --pkg gio-2.0
          --pkg gtk4 --pkg libadwaita-1
          ${_gir_cppflags}
          --include=GLib-2.0
          --include=GObject-2.0
          --include=Gio-2.0
          --include=Gtk-4.0
          --include=Adw-1
          --include=GNostr-1.0
          --add-include-path ${CMAKE_BINARY_DIR}/nostr-gobject/gir
          --output ${_gir_file}
          ${_gir_input}
      COMMAND ${G_IR_COMPILER}
          --includedir ${CMAKE_BINARY_DIR}/nostr-gobject/gir
          ${_gir_file} -o ${_typelib}
      DEPENDS ${_gir_lib_dep} nostr_gtk_portable ${_gir_contract_dep} ${_gir_input}
      COMMENT "Generating GNostrGtk-1.0 GIR and typelib"
      COMMAND_EXPAND_LISTS
      VERBATIM
    )

    add_custom_target(nostr-gtk-gir ALL DEPENDS ${_typelib})

    # Ensure nostr-gobject GIR is built first if it exists (GNostrGtk depends on GNostr-1.0)
    if(TARGET nostr-gobject-gir)
      add_dependencies(nostr-gtk-gir nostr-gobject-gir)
    endif()

    install(FILES ${_gir_file}
            DESTINATION ${CMAKE_INSTALL_DATADIR}/gir-1.0)
    install(FILES ${_typelib}
            DESTINATION ${CMAKE_INSTALL_LIBDIR}/girepository-1.0)
  else()
    message(WARNING "g-ir-scanner/g-ir-compiler not found; GIR generation disabled")
  endif()
endif()

# ── pkg-config ───────────────────────────────────────────────────────
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/nostr-gtk-1.0.pc"
"prefix=${CMAKE_INSTALL_PREFIX}
exec_prefix=\${prefix}
libdir=\${exec_prefix}/${CMAKE_INSTALL_LIBDIR}
includedir=\${prefix}/${CMAKE_INSTALL_INCLUDEDIR}

Name: nostr-gtk-1.0
Description: GTK4/libadwaita widgets for Nostr — built on nostr-gobject
Version: ${NOSTR_GTK_VERSION}
Requires: glib-2.0 gobject-2.0 gio-2.0 gtk4 libadwaita-1 nostr-gtk-portable-1.0
Requires.private: nostr-gobject-1.0
Libs: -L\${libdir} -lnostr-gtk-1.0
Cflags: -I\${includedir} -I\${includedir}/nostr-gtk-1.0
")

install(FILES "${CMAKE_CURRENT_BINARY_DIR}/nostr-gtk-1.0.pc"
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/pkgconfig)
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/nostr-gtk-portable-1.0.pc"
"prefix=${CMAKE_INSTALL_PREFIX}
exec_prefix=\${prefix}
libdir=\${exec_prefix}/${CMAKE_INSTALL_LIBDIR}
includedir=\${prefix}/${CMAKE_INSTALL_INCLUDEDIR}

Name: nostr-gtk-portable-1.0
Description: App-independent Nostr parsing and GTK widgets
Version: ${NOSTR_GTK_VERSION}
Requires: glib-2.0 gobject-2.0 gio-2.0 gtk4 libadwaita-1
Requires.private: nostr-gobject-1.0 libxml-2.0
Libs: -L\${libdir} -lnostr-gtk-portable-1.0
Libs.private: -lnip19 -lnip34 -lnostr
Cflags: -I\${includedir}
")
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/nostr-gtk-portable-1.0.pc"
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/pkgconfig)

# ── Installation ─────────────────────────────────────────────────────
install(TARGETS nostr_gtk_portable
  ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
  LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
  RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
# A hand-written imported target is needed until nostr_gobject and nip19
# themselves provide CMake export sets. Locate the installed library at use
# time rather than recording a build-tree path.
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/NostrGtkPortableConfig.cmake"
"include(CMakeFindDependencyMacro)
find_dependency(PkgConfig)
pkg_check_modules(NGTP_DEPS REQUIRED IMPORTED_TARGET gtk4>=4.6 libadwaita-1>=1.2 glib-2.0>=2.70 gio-2.0>=2.70 json-glib-1.0)
get_filename_component(_ngtp_prefix \"\${CMAKE_CURRENT_LIST_DIR}/../../..\" ABSOLUTE)
find_library(_ngtp_library NAMES nostr-gtk-portable-1.0 PATHS \"\${_ngtp_prefix}/${CMAKE_INSTALL_LIBDIR}\" NO_DEFAULT_PATH REQUIRED)
if(NOT TARGET NostrGtk::Portable)
  add_library(NostrGtk::Portable UNKNOWN IMPORTED)
  set_target_properties(NostrGtk::Portable PROPERTIES
    IMPORTED_LOCATION \"\${_ngtp_library}\"
    INTERFACE_INCLUDE_DIRECTORIES \"\${_ngtp_prefix}/${CMAKE_INSTALL_INCLUDEDIR}\"
    INTERFACE_LINK_LIBRARIES PkgConfig::NGTP_DEPS)
endif()
")
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/NostrGtkPortableConfig.cmake"
  DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/NostrGtkPortable)
install(TARGETS nostr_gtk
  ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
  LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
  RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)

install(FILES ${NOSTR_GTK_HEADERS}
        DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/nostr-gtk-1.0)
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/nostr-gtk-version.h"
        DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/nostr-gtk-1.0)

# ── Tests ────────────────────────────────────────────────────────────
if(BUILD_TESTING)
  include(${CMAKE_SOURCE_DIR}/cmake/GnTest.cmake)

  if(BLUEPRINT_COMPILER)
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    add_test(NAME nostr-gtk-resource-build
      COMMAND ${Python3_EXECUTABLE}
        ${PROJECT_ROOT}/tests/common/test_blueprint_resources.py --component nostr-gtk
        --blueprint-compiler "${BLUEPRINT_COMPILER}"
        --generator "${CMAKE_GENERATOR}"
        --make-program "${CMAKE_MAKE_PROGRAM}")
    set_tests_properties(nostr-gtk-resource-build PROPERTIES
      TIMEOUT 120
      LABELS "build;resource;unit;nostr-gtk")
  endif()

  gn_add_gtest_xvfb(test_nostr_gtk_portable
    SOURCES tests/test_portable.c
    LIBS nostr_gtk_portable nip19 PkgConfig::GTK4 PkgConfig::GLIB2
  )
  target_include_directories(test_nostr_gtk_portable PRIVATE ${PROJECT_ROOT}/tests/common)

  gn_add_gtest(test_nostr_gtk_markdown_pango
    SOURCES tests/test_markdown_pango.c
    LIBS nostr_gtk_portable PkgConfig::GTK4 PkgConfig::GLIB2
  )

  # nostrc-8xfib.3: shared OG parser (no display) and provider-driven card.
  gn_add_gtest(test_nostr_gtk_og_metadata
    SOURCES tests/test_og_metadata.c
    LIBS nostr_gtk_portable PkgConfig::GTK4 PkgConfig::GLIB2)
  gn_add_gtest_xvfb(test_nostr_gtk_og_preview_card
    SOURCES tests/test_og_preview_card.c
    LIBS nostr_gtk_portable PkgConfig::GTK4 PkgConfig::GLIB2)
  target_include_directories(test_nostr_gtk_og_preview_card PRIVATE ${PROJECT_ROOT}/tests/common)
  set_tests_properties(test_nostr_gtk_og_preview_card PROPERTIES SKIP_RETURN_CODE 77)

  # nostrc-8xfib.6: resolver contract and reference card (fake resolver).
  gn_add_gtest_xvfb(test_nostr_gtk_reference_card
    SOURCES tests/test_reference_card.c
    LIBS nostr_gtk_portable nip19 PkgConfig::GTK4 PkgConfig::GLIB2)
  target_include_directories(test_nostr_gtk_reference_card PRIVATE ${PROJECT_ROOT}/tests/common)

  # nostrc-8xfib.4: bounded decode, injected media source, viewer and player.
  gn_add_gtest_xvfb(test_nostr_gtk_media
    SOURCES tests/test_media.c
    LIBS nostr_gtk_portable PkgConfig::GTK4 PkgConfig::GLIB2
  )
  target_include_directories(test_nostr_gtk_media PRIVATE ${PROJECT_ROOT}/tests/common)
  add_test(NAME nostr_gtk_portable_media_lint
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/check_portable_media.py
            ${CMAKE_CURRENT_SOURCE_DIR}/src)
  add_test(NAME nostr_gtk_portable_media_lint_selftest
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/check_portable_media.py
            --self-test)
  if(COMMAND nostrc_describe_test)
    nostrc_describe_test(nostr_gtk_portable_media_lint OWNER nostr.gtk
      INPUTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/check_portable_media.py" "${CMAKE_CURRENT_SOURCE_DIR}/src")
    nostrc_describe_test(nostr_gtk_portable_media_lint_selftest OWNER nostr.gtk
      INPUTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/check_portable_media.py")
  endif()

  if (TARGET nostr-gtk-i18n)
  gn_add_gtest_xvfb(test_nostr_gtk_portable_i18n
    SOURCES tests/test_portable_i18n.c
    LIBS nostr_gtk_portable PkgConfig::GTK4 PkgConfig::GLIB2)
  target_include_directories(test_nostr_gtk_portable_i18n PRIVATE ${PROJECT_ROOT}/tests/common)
  target_compile_definitions(test_nostr_gtk_portable_i18n PRIVATE
    NOSTR_GTK_TEST_LOCALEDIR="${nostr-gtk_LOCALE_BUILD_DIR}")
  set_tests_properties(test_nostr_gtk_portable_i18n PROPERTIES SKIP_RETURN_CODE 77)
  endif()
  add_test(NAME nostr_gtk_portable_potfiles
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/cmake/nostrc-check-potfiles.py
            ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/po/POTFILES
            ${NOSTR_GTK_PORTABLE_SOURCES} ${NOSTR_GTK_ISSUE_MODEL_SOURCES})
  if(COMMAND nostrc_describe_test)
    nostrc_describe_test(nostr_gtk_portable_potfiles OWNER nostr.gtk
      INPUTS "${CMAKE_SOURCE_DIR}/cmake/nostrc-check-potfiles.py"
        "${CMAKE_CURRENT_SOURCE_DIR}/po/POTFILES"
        ${NOSTR_GTK_PORTABLE_SOURCES} ${NOSTR_GTK_ISSUE_MODEL_SOURCES})
  endif()

  # NIP-34 issue model (nostrc-8xfib.5): GTK-free, no display.
  gn_add_gtest(test_nostr_gtk_nip34_issue_model
    SOURCES tests/test_nip34_issue_model.c
    LIBS gn_issue_model PkgConfig::GLIB2 PkgConfig::GIO2)
  target_compile_definitions(test_nostr_gtk_nip34_issue_model PRIVATE
    NOSTR_GTK_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
  # The shared issue form with mock services: consent before any call.
  gn_add_gtest_xvfb(test_nostr_gtk_nip34_issue_view
    SOURCES tests/test_nip34_issue_view.c
    LIBS nostr_gtk_portable PkgConfig::GTK4 PkgConfig::ADW PkgConfig::GLIB2)
  target_include_directories(test_nostr_gtk_nip34_issue_view PRIVATE
    ${PROJECT_ROOT}/tests/common ${CMAKE_SOURCE_DIR}/libnostr/include)
  nostrc_link_archives(test_nostr_gtk_nip34_issue_view PRIVATE nip34)

  gn_add_gtest(test_nostr_gtk_content_parser
    SOURCES tests/test_content_parser.c
    LIBS    gn_content_parser nip19 PkgConfig::GLIB2
  )

  # Standalone core widget test: links nostr_gtk without any Gnostr app
  # objects, so it fails to link if the core regresses into app symbols.
  gn_add_gtest_xvfb(test_nostr_gtk_standalone_core
    SOURCES tests/test_standalone_core.c
    LIBS    nostr_gtk PkgConfig::GTK4 PkgConfig::ADW PkgConfig::GLIB2 PkgConfig::GOBJECT2
  )
  target_include_directories(test_nostr_gtk_standalone_core PRIVATE ${PROJECT_ROOT}/tests/common)

  # This GTK-only fixture needs neither Gnostr objects nor its schemas.
  gn_add_gtest_xvfb(test_nostr_gtk_bind_latency_budget
    SOURCES tests/test_bind_latency_budget.c
    LIBS PkgConfig::GTK4
    TIMEOUT 120
  )
  target_include_directories(test_nostr_gtk_bind_latency_budget PRIVATE
    ${CMAKE_SOURCE_DIR}/tests/common)

  # Run the CPU-relative regression check alone, after functional tests.
  if(XVFB_RUN)
    add_test(NAME test_nostr_gtk_bind_latency_perf
      COMMAND ${XVFB_RUN} -a $<TARGET_FILE:test_nostr_gtk_bind_latency_budget>)
  else()
    add_test(NAME test_nostr_gtk_bind_latency_perf
      COMMAND $<TARGET_FILE:test_nostr_gtk_bind_latency_budget>)
  endif()
  set_tests_properties(test_nostr_gtk_bind_latency_perf PROPERTIES
    RUN_SERIAL TRUE TIMEOUT 120
    LABELS "gtk;widget;perf"
    ENVIRONMENT "NOSTRC_TEST_PERF=1")

  # GtkListView fixtures with mock items: like the latency budget above they
  # use neither nostr-gtk nor Gnostr symbols, so they link GTK alone. (The
  # note-card measurement test uses the Gnostr-owned row and lives in
  # apps/gnostr/tests.)
  set(_nostr_gtk_fixture_libs
    PkgConfig::GTK4 PkgConfig::ADW PkgConfig::GLIB2 PkgConfig::GOBJECT2)
  gn_add_gtest_xvfb(test_nostr_gtk_listview_recycle_stress
    SOURCES tests/test_listview_recycle_stress.c
    LIBS    ${_nostr_gtk_fixture_libs}
    TIMEOUT 120)
  gn_add_gtest_xvfb(test_nostr_gtk_widget_churn_leaks
    SOURCES tests/test_widget_churn_leaks.c
    LIBS    ${_nostr_gtk_fixture_libs}
    TIMEOUT 120)
  gn_add_gtest_xvfb(test_nostr_gtk_thread_view_bounded
    SOURCES tests/test_thread_view_bounded_load.c
    LIBS    ${_nostr_gtk_fixture_libs}
    TIMEOUT 120)
  # GTK 4.24 macOS frame-timing tolerance (nostrc-ykxf): shared header.
  foreach(_gtk_fixture_test
      test_nostr_gtk_listview_recycle_stress
      test_nostr_gtk_widget_churn_leaks
      test_nostr_gtk_thread_view_bounded)
    target_include_directories(${_gtk_fixture_test} PRIVATE
      ${CMAKE_SOURCE_DIR}/tests/common)
  endforeach()

  # Every display test reaches Pango/fontconfig's process caches, the upstream
  # leaks named in tests/lsan.supp (nostrc-ydtdf). Their recursive
  # FcConfigValues stacks pass ASan's default 30 frames before the named owner.
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND (GNOSTR_ENABLE_ASAN OR GO_ENABLE_ASAN))
    foreach(_gtk_display_test
        test_nostr_gtk_portable test_nostr_gtk_og_preview_card
        test_nostr_gtk_reference_card test_nostr_gtk_media
        test_nostr_gtk_portable_i18n test_nostr_gtk_nip34_issue_view
        test_nostr_gtk_standalone_core test_nostr_gtk_bind_latency_budget
        test_nostr_gtk_bind_latency_perf test_nostr_gtk_listview_recycle_stress
        test_nostr_gtk_widget_churn_leaks test_nostr_gtk_thread_view_bounded)
      if(TEST ${_gtk_display_test})
        set_property(TEST ${_gtk_display_test} APPEND PROPERTY ENVIRONMENT
          "LSAN_OPTIONS=suppressions=${CMAKE_CURRENT_SOURCE_DIR}/tests/lsan.supp:print_suppressions=1")
        set_property(TEST ${_gtk_display_test} APPEND PROPERTY ENVIRONMENT_MODIFICATION
          "ASAN_OPTIONS=string_append::malloc_context_size=100")
      endif()
    endforeach()
  endif()
endif()

include("${CMAKE_CURRENT_SOURCE_DIR}/TestInventory.cmake")
