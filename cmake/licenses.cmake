# Licence notices for the third-party code the programs link. The engine's packages come from its committed trees
# (cmake/dependencies.cmake), so their notices are read from the engine submodule at its pinned commit. `cmake
# --install` puts them in share/centurion/licenses/<package>/ as the third-party-licenses component; Impulsor's own
# notices are installed separately (docs/impulsor.md). Configure fails when an expected notice is missing, so a pin
# that moves or renames one is noticed before a release.

include_guard(GLOBAL)

set(_centurion_licenses "share/centurion/licenses")

# centurion_install_notice(<package> <file>...): installs each file, relative to the package's source directory.
function(centurion_install_notice package)
  set(source_dir "${CPM_PACKAGE_${package}_SOURCE_DIR}")
  if(NOT source_dir OR NOT IS_DIRECTORY "${source_dir}")
    message(FATAL_ERROR "No source directory for ${package}, whose licence notice the programs must carry")
  endif()
  foreach(name IN LISTS ARGN)
    if(NOT EXISTS "${source_dir}/${name}")
      message(FATAL_ERROR "Licence notice missing for ${package}: ${source_dir}/${name}")
    endif()
    install(FILES "${source_dir}/${name}" DESTINATION "${_centurion_licenses}/${package}"
            COMPONENT third-party-licenses)
  endforeach()
endfunction()

# centurion_install_header_notice(<package> <header> <regex>): Lua, SQLite and one file of RE2 carry a
# notice in a source header, not in a file of its own; the matching comment
# block is written to NOTICE in the build tree and installed.
function(centurion_install_header_notice package header regex)
  set(source_dir "${CPM_PACKAGE_${package}_SOURCE_DIR}")
  if(NOT EXISTS "${source_dir}/${header}")
    message(FATAL_ERROR "Licence notice missing for ${package}: ${source_dir}/${header}")
  endif()
  file(READ "${source_dir}/${header}" text)
  string(REGEX MATCH "${regex}" notice "${text}")
  if(NOT notice)
    message(FATAL_ERROR "Licence notice not found in ${source_dir}/${header}")
  endif()
  set(out "${CMAKE_BINARY_DIR}/licenses/${package}/NOTICE")
  file(WRITE "${out}" "From ${header}:\n\n${notice}\n")
  install(FILES "${out}" DESTINATION "${_centurion_licenses}/${package}" COMPONENT third-party-licenses)
endfunction()

install(FILES "${PROJECT_SOURCE_DIR}/LICENSE" DESTINATION "${_centurion_licenses}/centurion"
        COMPONENT third-party-licenses)
if(NOT EXISTS "${PROJECT_SOURCE_DIR}/extern/centurion-engine/LICENSE")
  message(FATAL_ERROR "Licence notice missing for centurion-engine: extern/centurion-engine/LICENSE")
endif()
install(FILES "${PROJECT_SOURCE_DIR}/extern/centurion-engine/LICENSE"
        DESTINATION "${_centurion_licenses}/centurion-engine" COMPONENT third-party-licenses)

centurion_install_notice(absl LICENSE)
centurion_install_notice(botan license.txt)
centurion_install_notice(etcli LICENSE)
centurion_install_notice(glaze LICENSE)
centurion_install_notice(quill LICENSE)
centurion_install_notice(re2 LICENSE)
centurion_install_notice(uuidv7 LICENSE)
centurion_install_header_notice(lua src/lua.h "Copyright \\(C\\) [0-9-]+ Lua\\.org, PUC-Rio\\..*OTHER DEALINGS IN THE SOFTWARE\\.")
centurion_install_header_notice(re2 util/rune.cc "The authors of this software are Rob Pike.*PARTICULAR PURPOSE\\.")
centurion_install_header_notice(sqlite sqlite3.h "The author disclaims copyright[^\n]*\n[^\n]*\n[^\n]*\n[^\n]*\n[^\n]*\n[^\n]*give\\.")

# On macOS the release archive ships this LLVM's libc++, libc++abi and libunwind beside the programs, so it carries
# LLVM's licence. Elsewhere they are linked statically, which LLVM's exception covers.
if(APPLE)
  if(NOT EXISTS "${CENTURION_LLVM_ROOT}/LICENSE.TXT")
    message(FATAL_ERROR "Licence notice missing for LLVM: ${CENTURION_LLVM_ROOT}/LICENSE.TXT")
  endif()
  install(FILES "${CENTURION_LLVM_ROOT}/LICENSE.TXT" DESTINATION "${_centurion_licenses}/llvm"
          COMPONENT third-party-licenses)
endif()
