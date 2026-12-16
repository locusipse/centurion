# Third-party packages (ADR-0058). Centurion uses one dependency set: the
# engine's. Every package the engine vendors (sqlite, lua, botan, uuidv7,
# abseil, re2, etcli-cpp, glaze, quill, Catch2) comes from the engine's committed
# trees under extern/centurion-engine/vendor/, at the engine's pins, so this
# repository vendors nothing of its own yet.
#
# A package the engine doesn't have is declared here, pinned by release-archive
# URL and SHA256, and committed under this repository's own vendor/ (the
# engine's rules: its docs/dependencies.md and vendor/README.md). Point
# CPM_SOURCE_CACHE at vendor/ then, and keep the engine's packages coming from
# the engine.

include_guard(GLOBAL)

set(CPM_SOURCE_CACHE "${PROJECT_SOURCE_DIR}/extern/centurion-engine/vendor" CACHE PATH
    "Committed third-party source cache: the engine's, while Centurion vendors nothing of its own")
# Never substitute an ambient installation for a pinned package.
set(CPM_USE_LOCAL_PACKAGES OFF CACHE BOOL "" FORCE)
set(CPM_LOCAL_PACKAGES_ONLY OFF CACHE BOOL "" FORCE)

include("${CMAKE_CURRENT_LIST_DIR}/CPM.cmake")

# Catch2, for the colocated tests. The engine adds it only as a top-level
# project, so Centurion declares it with the engine's exact arguments, which
# resolve to the engine's committed tree.
if(BUILD_TESTING)
  CPMAddPackage(
    NAME Catch2
    VERSION 3.16.1
    URL "https://codeload.github.com/catchorg/Catch2/tar.gz/refs/tags/v3.16.1"
    URL_HASH "SHA256=d16bd1b8b2364918bd472cb216394acb93bde6784890df0d91bccfb3f28d777d"
    SYSTEM YES
    OPTIONS
      "CATCH_INSTALL_DOCS OFF"
      "CATCH_INSTALL_EXTRAS OFF"
      "CATCH_DEVELOPMENT_BUILD OFF")
  if(NOT TARGET Catch2::Catch2WithMain)
    message(FATAL_ERROR "BUILD_TESTING is ON but Catch2::Catch2WithMain was not provided by the engine's vendor/.")
  endif()
  list(APPEND CMAKE_MODULE_PATH "${Catch2_SOURCE_DIR}/extras")
  include(Catch)
endif()
