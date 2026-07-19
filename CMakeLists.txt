cmake_minimum_required(VERSION 4.3)

# ------------------------------------------------------------------------------
# Guard against in-source builds — BEFORE project() so a bare `cmake .` aborts
# before compiler detection writes CMakeCache.txt/CMakeFiles into the source
# root. Only rejects the degenerate case where the build tree == source tree;
# building into build/<preset> is unaffected.
# ------------------------------------------------------------------------------
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_BINARY_DIR)
  message(
    FATAL_ERROR
      "In-source builds are not allowed. Configure into a build directory, e.g.:\n"
      "  cmake --preset debug   (build tree: build/debug)")
endif()

# Enable experimental `import std;` support. This MUST be set before project()
# enables the CXX language. The value is a per-release gate UUID (discoverable
# by grepping the cmake binary for CxxImportStd), so select it for every CMake
# minor release the project supports.
if(CMAKE_VERSION VERSION_LESS 4.4)
  set(CMAKE_EXPERIMENTAL_CXX_IMPORT_STD
      "451f2fe2-a8a2-47c3-bc32-94786d8fc91b") # CMake 4.3.x
elseif(CMAKE_VERSION VERSION_LESS 4.5)
  set(CMAKE_EXPERIMENTAL_CXX_IMPORT_STD
      "f35a9ac6-8463-4d38-8eec-5d6008153e7d") # CMake 4.4.x
else()
  message(
    FATAL_ERROR
      "Unsupported CMake ${CMAKE_VERSION}: update the CxxImportStd experimental UUID")
endif()

# ------------------------------------------------------------------------------
# Project
# ------------------------------------------------------------------------------
project(
  centurion
  VERSION 0.1.0
  DESCRIPTION "Workflow agent runner daemon and CLI"
  LANGUAGES C CXX)

# ------------------------------------------------------------------------------
# Editor / tooling integration
#
# Always emit compile_commands.json (for clangd, nvim, clang-tidy, etc.). The
# database itself lives in the out-of-source build dir; at the top level we also
# symlink it to the source root, where clangd discovers it with zero config.
# Only the symlink lands in the tree (it's git-ignored). It's recreated on every
# configure, so it always points at the build you last configured — keep a debug
# build configured for editor tooling.
# ------------------------------------------------------------------------------
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(PROJECT_IS_TOP_LEVEL)
  file(REMOVE "${CMAKE_SOURCE_DIR}/compile_commands.json")
  file(CREATE_LINK "${CMAKE_BINARY_DIR}/compile_commands.json"
       "${CMAKE_SOURCE_DIR}/compile_commands.json" SYMBOLIC)
endif()

# ------------------------------------------------------------------------------
# Language standard: C++23 and beyond, no compiler extensions
# ------------------------------------------------------------------------------
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# ------------------------------------------------------------------------------
# C++ modules — this is a modules-first codebase (see CLAUDE.md).
#
# Module dependency scanning requires the Ninja generator (the presets pin it).
# `import std;` is still experimental in CMake and gated behind a per-release
# UUID, set above project() in CMAKE_EXPERIMENTAL_CXX_IMPORT_STD.
#
# `import std;` is opted in per-target via the CXX_MODULE_STD property (see
# src/{lib,cmd}/*/CMakeLists.txt) — NOT globally. Forcing it on third-party library
# targets (spdlog/simdjson) only makes them drag in the std module and breaks
# their configure, so it's scoped to our own executables.
# ------------------------------------------------------------------------------

# ------------------------------------------------------------------------------
# Defaults that only apply when centurion is the top-level project
# ------------------------------------------------------------------------------
if(PROJECT_IS_TOP_LEVEL)
  # Put all build artifacts in predictable locations.
  set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
  set(CMAKE_LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib")
  set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib")

  # Default to a Release build if the user didn't pick one (single-config gens).
  get_property(_is_multi_config GLOBAL PROPERTY GENERATOR_IS_MULTI_CONFIG)
  if(NOT _is_multi_config AND NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE
        "RelWithDebInfo"
        CACHE STRING "Build type" FORCE)
    set_property(CACHE CMAKE_BUILD_TYPE PROPERTY STRINGS Debug Release
                                                 RelWithDebInfo MinSizeRel)
  endif()

  # Prefer position-independent code and hidden visibility by default.
  set(CMAKE_POSITION_INDEPENDENT_CODE ON)
  set(CMAKE_CXX_VISIBILITY_PRESET hidden)
  set(CMAKE_VISIBILITY_INLINES_HIDDEN ON)
endif()

# ------------------------------------------------------------------------------
# Standard install directory layout (bin/, lib/, etc.)
# ------------------------------------------------------------------------------
include(GNUInstallDirs)

# The daemon's reversible schema history is part of the native runtime
# artifact. Keep it beneath the conventional architecture-independent data
# directory so an arbitrary --prefix install remains self-contained.
install(
  DIRECTORY "${PROJECT_SOURCE_DIR}/migrations/"
  DESTINATION "${CMAKE_INSTALL_DATADIR}/centurion/migrations"
  FILES_MATCHING
  PATTERN "*.up.sql"
  PATTERN "*.down.sql")

# ------------------------------------------------------------------------------
# Options
# ------------------------------------------------------------------------------
option(CENTURION_WARNINGS_AS_ERRORS "Treat compiler warnings as errors" OFF)
option(CENTURION_ENABLE_SANITIZERS "Enable ASan/UBSan in Debug builds" OFF)
option(CENTURION_ENABLE_THREAD_SANITIZER "Enable ThreadSanitizer in Debug builds" OFF)
option(CENTURION_BUILD_CLI "Build the centurion CLI" ON)
option(CENTURION_BUILD_DAEMON "Build the centurion daemon" ON)

include(CTest)

# ------------------------------------------------------------------------------
# Shared compile settings, consumed by every target via target_link_libraries.
# These are INTERFACE libraries: they carry flags, not code.
# ------------------------------------------------------------------------------

# centurion::options — language level + project-wide build settings.
add_library(centurion_options INTERFACE)
add_library(centurion::options ALIAS centurion_options)
target_compile_features(centurion_options INTERFACE cxx_std_23)

# centurion::warnings — a strict, portable warning set.
add_library(centurion_warnings INTERFACE)
add_library(centurion::warnings ALIAS centurion_warnings)

set(_clang_gcc_warnings
    -Wall
    -Wextra
    -Wpedantic
    -Wshadow
    -Wnon-virtual-dtor
    -Wold-style-cast
    -Wcast-align
    -Wunused
    -Woverloaded-virtual
    -Wconversion
    -Wsign-conversion
    -Wnull-dereference
    -Wdouble-promotion
    -Wformat=2
    -Wimplicit-fallthrough)

set(_msvc_warnings /W4 /permissive-)

target_compile_options(
  centurion_warnings
  INTERFACE
    $<$<OR:$<CXX_COMPILER_ID:Clang>,$<CXX_COMPILER_ID:AppleClang>,$<CXX_COMPILER_ID:GNU>>:${_clang_gcc_warnings}>
    # libc++ necessarily names its standard-library module `std`; CMake's
    # synthesized module target can inherit our warning policy under sanitizers.
    $<$<OR:$<CXX_COMPILER_ID:Clang>,$<CXX_COMPILER_ID:AppleClang>>:-Wno-reserved-module-identifier>
    $<$<CXX_COMPILER_ID:MSVC>:${_msvc_warnings}>)

if(CENTURION_WARNINGS_AS_ERRORS)
  target_compile_options(
    centurion_warnings
    INTERFACE
      $<$<OR:$<CXX_COMPILER_ID:Clang>,$<CXX_COMPILER_ID:AppleClang>,$<CXX_COMPILER_ID:GNU>>:-Werror>
      $<$<CXX_COMPILER_ID:MSVC>:/WX>)
endif()

# Optional sanitizers. Apply them to the configured directory tree so vendored
# C++ runtimes and generated implementation code use the same instrumentation
# as their header consumers. In particular, Protobuf's inline contiguous-
# container annotations are invalid when libprotobuf is built unsanitized but
# Centurion is sanitized.
if(CENTURION_ENABLE_SANITIZERS AND CENTURION_ENABLE_THREAD_SANITIZER)
  message(FATAL_ERROR "CENTURION_ENABLE_SANITIZERS (ASan/UBSan) and CENTURION_ENABLE_THREAD_SANITIZER are mutually exclusive; "
                      "configure the asan and tsan presets into their own build directories instead.")
endif()

if(CENTURION_ENABLE_SANITIZERS)
  if(CMAKE_CXX_COMPILER_ID MATCHES "^(Clang|AppleClang|GNU)$")
    add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
    add_link_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
  endif()
endif()

# ThreadSanitizer gets its own option and build directory. It cannot be combined
# with ASan, and it carries the same whole-project instrumentation requirement:
# the daemon's bounded stream adapter hands items across a producer thread and a
# consumer loop, so an uninstrumented dependency would silently hide exactly the
# races this build exists to surface.
if(CENTURION_ENABLE_THREAD_SANITIZER)
  if(CMAKE_CXX_COMPILER_ID MATCHES "^(Clang|AppleClang|GNU)$")
    add_compile_options(-fsanitize=thread -fno-omit-frame-pointer)
    add_link_options(-fsanitize=thread -fno-omit-frame-pointer)
  endif()
endif()

# ------------------------------------------------------------------------------
# Third-party dependencies (CPM)
#
# Vendored release archives live in vendor/ and are committed, so once a
# dependency is fetched the build never touches the network again.
# ------------------------------------------------------------------------------
set(CPM_SOURCE_CACHE
    "${CMAKE_CURRENT_SOURCE_DIR}/vendor"
    CACHE PATH "Directory where CPM vendors third-party sources")

# Bootstrap CPM.cmake on first configure if it isn't checked in yet. The
# scripts/get_cpm.sh helper does the same thing for command-line/CI use.
set(_cpm_file "${CMAKE_CURRENT_SOURCE_DIR}/cmake/CPM.cmake")
if(NOT EXISTS "${_cpm_file}")
  message(STATUS "Downloading latest CPM.cmake -> ${_cpm_file}")
  file(
    DOWNLOAD
    "https://github.com/cpm-cmake/CPM.cmake/releases/latest/download/CPM.cmake"
    "${_cpm_file}"
    STATUS _cpm_status
    TLS_VERIFY ON)
  list(GET _cpm_status 0 _cpm_status_code)
  if(NOT _cpm_status_code EQUAL 0)
    file(REMOVE "${_cpm_file}")
    list(GET _cpm_status 1 _cpm_status_msg)
    message(FATAL_ERROR "Failed to download CPM.cmake: ${_cpm_status_msg}")
  endif()
endif()

include("${_cpm_file}")

# Third-party libraries are declared in cmake/dependencies.cmake. Current set:
#   * spdlog   1.17.0     — logging       (https://github.com/gabime/spdlog)
#   * simdjson 4.6.4      — JSON parsing  (https://github.com/simdjson/simdjson)
#   * SQLite   3.53.3      — durable store (https://sqlite.org)
#   * Lua      5.5.0       — workflow language (https://www.lua.org)
#   * libuv    1.52.1      — event backend (https://libuv.org)
#   * libcurl  8.21.0      — HTTP transport (https://curl.se/libcurl)
#   * FTXUI    7.0.0       — terminal UI (https://github.com/ArthurSonzogni/FTXUI)
#   * Catch2   3.15.0      — testing       (https://github.com/catchorg/Catch2)
#   * Abseil   20250512.1 — Protobuf support (https://github.com/abseil/abseil-cpp)
#   * Protobuf 35.1       — service contracts (https://github.com/protocolbuffers/protobuf)
#   * Botan    3.12.0     — cryptographic primitives (https://botan.randombit.net)
#   * uuidv7-h 0.1.6      — UUIDv7 generation (https://github.com/LiosK/uuidv7-h)
#   * CLI11    2.6.2      — command-line parsing (https://github.com/CLIUtils/CLI11)
include(cmake/dependencies.cmake)

# ------------------------------------------------------------------------------
# Subdirectories
# ------------------------------------------------------------------------------
# Reusable libraries are configured before the optional command targets that
# consume them.
add_subdirectory(src/lib)
add_subdirectory(src/cmd)

include(cmake/architecture.cmake)
centurion_assert_target_architecture(
  SHARED_DIRECTORY "${PROJECT_SOURCE_DIR}/src/lib"
  CLI_DIRECTORY "${PROJECT_SOURCE_DIR}/src/cmd/cli"
  DAEMON_DIRECTORY "${PROJECT_SOURCE_DIR}/src/cmd/daemon"
  CLIENT_EXECUTION_TARGETS centurion::store centurion::workflow
                           centurion::model centurion::activity)

if(BUILD_TESTING)
  add_subdirectory(tests)
endif()

# ------------------------------------------------------------------------------
# Summary
# ------------------------------------------------------------------------------
message(STATUS "centurion ${PROJECT_VERSION} configured")
message(STATUS "  C++ standard ......... ${CMAKE_CXX_STANDARD}")
message(STATUS "  Build type ........... ${CMAKE_BUILD_TYPE}")
message(STATUS "  Compiler ............. ${CMAKE_CXX_COMPILER_ID} "
               "${CMAKE_CXX_COMPILER_VERSION}")
message(STATUS "  Build daemon ......... ${CENTURION_BUILD_DAEMON}")
message(STATUS "  Build CLI ............ ${CENTURION_BUILD_CLI}")
message(STATUS "  Warnings as errors ... ${CENTURION_WARNINGS_AS_ERRORS}")
message(STATUS "  Sanitizers ........... ${CENTURION_ENABLE_SANITIZERS} (ASan/UBSan)")
message(STATUS "  ThreadSanitizer ...... ${CENTURION_ENABLE_THREAD_SANITIZER}")
