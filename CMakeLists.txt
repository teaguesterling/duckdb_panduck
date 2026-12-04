cmake_minimum_required(VERSION 3.5)

# Set extension name here
set(TARGET_NAME panduck)

set(EXTENSION_NAME ${TARGET_NAME}_extension)
set(LOADABLE_EXTENSION_NAME ${TARGET_NAME}_loadable_extension)

project(${TARGET_NAME})

# DuckDB's top-level CMake pins CMAKE_CXX_STANDARD to 11 in the CACHE, so a CACHE set
# here is a silent no-op. A plain (non-CACHE) set shadows it for this directory, and
# the per-target set_property below makes C++17 explicit regardless.
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Dependencies come from vcpkg (see vcpkg.json) rather than a vendored third_party/,
# matching duckdb_markdown / duckdb_webbed / duckdb_zim.
#   pugixml -- DOCX/ODT/EPUB XML parsing (word/document.xml, .opf, nav.xhtml)
#   minizip-ng -- ZIP container reading for the OOXML/ODF/EPUB archive formats. The
#                 same library and version duckdb-excel uses (vcpkg_ports/README.md),
#                 so a static link holding both has one zip library, not two.
#   zlib       -- minizip-ng's deflate, as in excel.
find_package(pugixml CONFIG REQUIRED)
find_package(ZLIB REQUIRED)
find_package(minizip-ng CONFIG REQUIRED)

# WASM SIDE-MODULE LINKING. The loadable .wasm is produced by a SEPARATE emcc step:
#
#   emcc <archive> -o <out>.wasm -O3 -sSIDE_MODULE=2 ... ${TO_BE_LINKED}
#
# and TO_BE_LINKED is set from DUCKDB_EXTENSION_PANDUCK_LINKED_LIBS alone
# (duckdb/extension/extension_build_tools.cmake, the EMSCRIPTEN block at ~L183). The
# target_link_libraries() calls further down are IGNORED by that link. Anything not
# named here is left as an unresolved import: the .wasm builds, CI goes green because
# it never instantiates the module, and the first call into any DOCX/ODT/EPUB reader
# throws in the user's browser.
#
# This is a known failure class in this family of extensions, shipped three times
# already -- duckdb_markdown#19, duckdb_webbed#96, duckdb_yaml#40.
#
# Resolved HERE rather than as a $<TARGET_FILE:> genexpr in extension_config.cmake:
# that file is evaluated in duckdb's scope, where these imported targets need not be
# defined, and an unresolvable genexpr expands to the EMPTY STRING rather than
# erroring -- which is precisely the silent success this block exists to prevent.
if(WASM_LOADABLE_EXTENSIONS)
  # Resolve the ARCHIVE behind an imported target.
  #
  # The dependencies are not shaped alike, which is why one property read is not enough:
  #   MINIZIP::minizip-ng STATIC IMPORTED  -- archive on IMPORTED_LOCATION_<CONFIG>
  #   ZLIB::ZLIB        UNKNOWN IMPORTED   -- the same, from CMake's FindZLIB
  #   pugixml::pugixml  INTERFACE IMPORTED -- NO location; forwards
  #                                           INTERFACE_LINK_LIBRARIES to pugixml::static
  # A $<TARGET_FILE:> genexpr is not a way out either: it is a hard error on an
  # INTERFACE library.
  function(_panduck_resolve_archive OUT TGT)
    set(${OUT}
        ""
        PARENT_SCOPE)
    if(NOT TARGET ${TGT})
      return()
    endif()
    get_target_property(_type ${TGT} TYPE)
    if(_type STREQUAL "INTERFACE_LIBRARY")
      get_target_property(_deps ${TGT} INTERFACE_LINK_LIBRARIES)
      if(_deps)
        foreach(_d IN LISTS _deps)
          if(TARGET ${_d})
            _panduck_resolve_archive(_found ${_d})
            if(_found)
              set(${OUT}
                  "${_found}"
                  PARENT_SCOPE)
              return()
            endif()
          endif()
        endforeach()
      endif()
      return()
    endif()
    get_target_property(_loc ${TGT} IMPORTED_LOCATION)
    if(NOT _loc)
      # Order matters. IMPORTED_CONFIGURATIONS commonly reads "DEBUG;RELEASE", so
      # taking the first entry that resolves links the DEBUG archive into a release
      # build -- which still links, still passes, and ships the wrong artifact.
      # Try the active config first, then optimised ones, and only then whatever
      # else the package happens to export.
      set(_prefer "")
      if(CMAKE_BUILD_TYPE)
        string(TOUPPER "${CMAKE_BUILD_TYPE}" _bt)
        list(APPEND _prefer ${_bt})
      endif()
      list(APPEND _prefer RELEASE RELWITHDEBINFO MINSIZEREL NOCONFIG)
      get_target_property(_cfgs ${TGT} IMPORTED_CONFIGURATIONS)
      if(_cfgs)
        list(APPEND _prefer ${_cfgs})
      endif()
      list(REMOVE_DUPLICATES _prefer)
      foreach(_c IN LISTS _prefer)
        get_target_property(_loc ${TGT} IMPORTED_LOCATION_${_c})
        if(_loc)
          break()
        endif()
      endforeach()
    endif()
    if(_loc)
      set(${OUT}
          "${_loc}"
          PARENT_SCOPE)
    endif()
  endfunction()

  _panduck_resolve_archive(_panduck_pugixml_lib pugixml::pugixml)
  _panduck_resolve_archive(_panduck_minizip_lib MINIZIP::minizip-ng)
  _panduck_resolve_archive(_panduck_zlib_lib ZLIB::ZLIB)
  if(_panduck_pugixml_lib
     AND _panduck_minizip_lib
     AND _panduck_zlib_lib)
    # minizip-ng BEFORE zlib: a static archive only satisfies symbols already wanted.
    set(DUCKDB_EXTENSION_PANDUCK_LINKED_LIBS
        "${_panduck_pugixml_lib};${_panduck_minizip_lib};${_panduck_zlib_lib}")
    # Printed so the CI log shows WHICH archives were linked -- a debug archive
    # resolves every symbol just as well as a release one, so the symbol check
    # downstream cannot tell them apart. This line is the only place that can.
    message(STATUS "panduck WASM link libs: ${DUCKDB_EXTENSION_PANDUCK_LINKED_LIBS}")
  else()
    # Fail the BUILD rather than emit a .wasm that loads and then throws.
    message(
      FATAL_ERROR
        "panduck: could not resolve pugixml/minizip-ng/zlib archive paths for the WASM link "
        "(pugixml='${_panduck_pugixml_lib}' minizip-ng='${_panduck_minizip_lib}' zlib='${_panduck_zlib_lib}')"
    )
  endif()
endif()

# The duck_block vocabulary header is VENDORED into src/include rather than reached
# through a submodule include path -- see src/include/duck_block_types.hpp for why, and
# for how to re-sync it against upstream.
include_directories(src/include)
# libpanduck: the format engine, with no DuckDB in it (issue #104).
# Built into the extension here; libpanduck/CMakeLists.txt builds it standalone
# in CI, which is what actually proves the seam holds.
include_directories(libpanduck/include)
# DuckDB vendors yyjson as its own target, so .ipynb parses with NO new dependency.
include_directories(duckdb/third_party/yyjson/include)

set(EXTENSION_SOURCES
    src/duck_block_repair.cpp
    # Embedded csv/tsv/json/jsonl data as tables (#188): the parser behind the seam,
    # the two SQL functions in front of it.
    libpanduck/src/embedded_table.cpp
    src/embedded_tables.cpp
    src/docx_reader.cpp
    libpanduck/src/docx.cpp
    src/panduck_extension.cpp
    src/epub_reader.cpp
    libpanduck/src/epub.cpp
    src/latex_reader.cpp
    src/latex_tokenizer.cpp
    libpanduck/src/latex_macros.cpp
    libpanduck/src/latex_tokenizer.cpp
    src/odt_reader.cpp
    libpanduck/src/odt.cpp
    src/mediawiki_reader.cpp
    libpanduck/src/mediawiki_scanner.cpp
    src/org_reader.cpp
    libpanduck/src/org_scanner.cpp
    src/rst_reader.cpp
    src/textile_reader.cpp
    libpanduck/src/textile_scanner.cpp
    libpanduck/src/rst_scanner.cpp
    src/ipynb_reader.cpp
    # The engine's own translation unit -- SpecVersion() and HasModule(). It was
    # NEVER in this list, so both were absent from the extension artifact entirely
    # (verified with nm: zero matches for panduck::HasModule). A caller would have
    # been a LINK error, not a wrong answer.
    libpanduck/src/panduck.cpp
    libpanduck/src/ipynb.cpp
    libpanduck/src/latex.cpp
    libpanduck/src/mediawiki.cpp
    libpanduck/src/org.cpp
    libpanduck/src/rst.cpp
    libpanduck/src/rtf.cpp
    libpanduck/src/textile.cpp
    # The shared ZIP container -- not a format module; docx, odt and epub each
    # read one (issue #104, L2). The DuckDB tail that remains is
    # src/container_status.cpp below, because the exception TYPES are SQL-visible
    # and so could not cross the seam. There used to be a src/zip_container.cpp
    # here too, a throwing duckdb::ZipContainer wrapper; the three readers moving
    # behind the seam took its last caller with them, so it is gone (issue #128).
    libpanduck/src/zip_container.cpp
    src/pandoc_block_convert.cpp
    src/pandoc_inline_convert.cpp
    src/pandoc_reader.cpp
    src/dblocks_reader.cpp
    src/pandoc_ast_map.cpp
    src/reader_registry.cpp
    src/reader_families.cpp
    src/reader_sniff.cpp
    src/rtf_reader.cpp
    src/supported_extensions.cpp
    # The DuckDB tail of container failure: five exception format strings, one
    # per ::panduck::ContainerStatus code (issue #104, L2). docx, odt and epub
    # report rather than throw once their cores are behind the seam, and their
    # exception TYPES are SQL-visible, so this is what keeps them identical.
    src/container_status.cpp
    src/table_read.cpp
    # ATTACH '<doc>' AS r (TYPE panduck): the document as a read-only catalog of views.
    src/attach_storage.cpp
    src/doc_table_scan.cpp
    src/doc_tables_function.cpp)

build_static_extension(${TARGET_NAME} ${EXTENSION_SOURCES})
build_loadable_extension(${TARGET_NAME} " " ${EXTENSION_SOURCES})

target_link_libraries(${EXTENSION_NAME} pugixml::pugixml MINIZIP::minizip-ng ZLIB::ZLIB
                      duckdb_yyjson)
target_link_libraries(${LOADABLE_EXTENSION_NAME} pugixml::pugixml MINIZIP::minizip-ng ZLIB::ZLIB
                      duckdb_yyjson)

# THIS IS WHY THE SHIPPED BINARY DOES NOT CHANGE when libpanduck gained a yyjson
# of its own (issue #123). libpanduck/src/ipynb.cpp includes
# panduck/yyjson_compat.hpp, which needs to know WHICH yyjson this build has:
#
#   defined here           the vendored copy linked just above, in
#                          `namespace duckdb_yyjson`
#   NOT defined (standalone) a global-scope `<yyjson.h>` from vcpkg/system,
#                          which libpanduck/CMakeLists.txt links as
#                          yyjson::yyjson
#
# It is defined by the EXTENSION build rather than defaulted on in the header so
# that this is the only build opting into DuckDB's copy: the standalone gate gets
# the plain C library, and NO artifact ever links two yyjson copies at once.
#
# It belongs on these targets and not in libpanduck/CMakeLists.txt, because it
# describes THIS composition -- the one that compiles libpanduck/src/*.cpp into
# the extension with duckdb/third_party/yyjson/include on the include path
# (see the include_directories call above).
target_compile_definitions(${EXTENSION_NAME} PRIVATE PANDUCK_YYJSON_VENDORED_DUCKDB)
target_compile_definitions(${LOADABLE_EXTENSION_NAME} PRIVATE PANDUCK_YYJSON_VENDORED_DUCKDB)

set_property(TARGET ${EXTENSION_NAME} PROPERTY CXX_STANDARD 17)
set_property(TARGET ${LOADABLE_EXTENSION_NAME} PROPERTY CXX_STANDARD 17)

# panduck::HasModule() COULD NOT ANSWER AT ALL IN THIS BUILD (issue #104).
#
# The first diagnosis was that it "returns false for every module", on the reasoning
# that libpanduck/CMakeLists.txt defines PANDUCK_WITH_<NAME> per module and this build
# defined none of them, compiling out every `#ifdef` branch. That was wrong, and the
# measurement that corrected it is worth keeping: `nm -C` on the built artifact found
# ZERO matches for `panduck::HasModule`, because libpanduck/src/panduck.cpp was not in
# EXTENSION_SOURCES. The function was absent, so a caller would have hit a LINK error
# rather than a quietly wrong answer.
#
# Both halves are fixed: panduck.cpp is now compiled in (see EXTENSION_SOURCES), and
# these definitions make the module branches real rather than compiled out.
#
# Nothing was broken either way, because HasModule still has no callers. That is
# precisely why it needed fixing now -- a function nobody calls stays wrong until the
# first person trusts it, and "wrong" here was two defects stacked, not one.
#
# These are listed explicitly rather than derived from EXTENSION_SOURCES. A glob over
# libpanduck/src/*.cpp would also match the companion translation units
# (latex_tokenizer, latex_macros, *_scanner) and invent module names that do not
# exist; latex alone is three files behind one option. The mapping from files to
# modules is a fact about the modules, not about the filenames.
#
# ONE LIST PER BUILD IS THE COST OF HAVING TWO BUILDS. When a reader moves behind the
# seam it must be added here AND in libpanduck/CMakeLists.txt -- the standalone build
# will not tell you about this one, since it is the extension that is wrong.
# ZIP is in this list and is NOT a format module. It is shared infrastructure
# (ZipContainer, behind the seam since #104 L2) rather than a reader, but
# HasModule() answers from the same PANDUCK_WITH_<NAME> definitions, and this
# build DOES compile it -- so leaving it out would make HasModule("zip") answer
# false about code that is linked in, which is the exact drift the comment above
# records for textile.
set(PANDUCK_BUILT_MODULES
    DOCX
    EPUB
    IPYNB
    LATEX
    MEDIAWIKI
    ODT
    ORG
    RST
    RTF
    TEXTILE
    ZIP)
foreach(_mod IN LISTS PANDUCK_BUILT_MODULES)
  target_compile_definitions(${EXTENSION_NAME} PRIVATE PANDUCK_WITH_${_mod})
  target_compile_definitions(${LOADABLE_EXTENSION_NAME} PRIVATE PANDUCK_WITH_${_mod})
endforeach()

install(
  TARGETS ${EXTENSION_NAME}
  EXPORT "${DUCKDB_EXPORT_SET}"
  LIBRARY DESTINATION "${INSTALL_LIB_DIR}"
  ARCHIVE DESTINATION "${INSTALL_LIB_DIR}")
