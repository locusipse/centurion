cmake_minimum_required(VERSION 4.3)

# This stays anchored to Centurion when this project is brought into a separate
# consumer through add_subdirectory(); CMAKE_SOURCE_DIR then belongs to the
# consumer.
set(CENTURION_SOURCE_ROOT "${CMAKE_CURRENT_SOURCE_DIR}")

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
if(PROJECT_IS_TOP_LEVEL)
  set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
  file(REMOVE "${CENTURION_SOURCE_ROOT}/compile_commands.json")
  file(CREATE_LINK "${CMAKE_BINARY_DIR}/compile_commands.json"
       "${CENTURION_SOURCE_ROOT}/compile_commands.json" SYMBOLIC)
endif()

# ------------------------------------------------------------------------------
# Language standard: C++23 minimum, no compiler extensions. A source consumer
# may select a newer standard before add_subdirectory(); its module graph must
# be built consistently at that standard rather than mixing its exported BMIs
# with C++23 dependency BMIs.
# ------------------------------------------------------------------------------
if(NOT DEFINED CMAKE_CXX_STANDARD)
  set(CMAKE_CXX_STANDARD 23)
endif()
if(CMAKE_CXX_STANDARD LESS 23)
  message(FATAL_ERROR "Centurion requires C++23 or later (got C++${CMAKE_CXX_STANDARD})")
endif()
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
  DIRECTORY "${CENTURION_SOURCE_ROOT}/migrations/"
  DESTINATION "${CMAKE_INSTALL_DATADIR}/centurion/migrations"
  FILES_MATCHING
  PATTERN "*.up.sql"
  PATTERN "*.down.sql")

# ------------------------------------------------------------------------------
# Options
# ------------------------------------------------------------------------------
option(CENTURION_WARNINGS_AS_ERRORS "Treat compiler warnings as errors" OFF)
set(CENTURION_SANITIZER
    ""
    CACHE STRING "Sanitizer set for Debug builds: 'address+undefined', 'thread', or empty for none")
set_property(CACHE CENTURION_SANITIZER PROPERTY STRINGS "" "address+undefined" "thread")
option(CENTURION_BUILD_CLI "Build the centurion CLI" ON)
option(CENTURION_BUILD_DAEMON "Build the centurion daemon" ON)
set(CENTURION_MIGRATIONS_PATH
    "${CENTURION_SOURCE_ROOT}/migrations"
    CACHE PATH
          "Default SQL migration directory for centurion::runtime; consumers may supply installed resources")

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
# Centurion is sanitized. ASan/UBSan combine; TSan is mutually exclusive with
# ASan at the compiler level, hence the single-choice selector.
if(CENTURION_SANITIZER STREQUAL "address+undefined")
  set(centurion_sanitize_flags -fsanitize=address,undefined)
elseif(CENTURION_SANITIZER STREQUAL "thread")
  set(centurion_sanitize_flags -fsanitize=thread)
elseif(NOT CENTURION_SANITIZER STREQUAL "")
  message(FATAL_ERROR "CENTURION_SANITIZER must be 'address+undefined', 'thread', or empty (got '${CENTURION_SANITIZER}')")
endif()
if(DEFINED centurion_sanitize_flags)
  if(CMAKE_CXX_COMPILER_ID MATCHES "^(Clang|AppleClang|GNU)$")
    add_compile_options(${centurion_sanitize_flags} -fno-omit-frame-pointer)
    add_link_options(${centurion_sanitize_flags} -fno-omit-frame-pointer)
  endif()
endif()

# ------------------------------------------------------------------------------
# Third-party dependencies (CPM)
#
# Vendored release archives live in vendor/ and are committed, so once a
# dependency is fetched the build never touches the network again.
# ------------------------------------------------------------------------------
set(CPM_SOURCE_CACHE
    "${CENTURION_SOURCE_ROOT}/vendor"
    CACHE PATH "Directory where CPM vendors third-party sources")

# Bootstrap CPM.cmake on first configure if it isn't checked in yet. The
# scripts/get_cpm.sh helper does the same thing for command-line/CI use.
set(_cpm_file "${CENTURION_SOURCE_ROOT}/cmake/CPM.cmake")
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
#   * gRPC     1.82.1     — daemon RPC transport (https://github.com/grpc/grpc);
#       reuses the Abseil and Protobuf above and vendors its own c-ares, re2,
#       zlib, and BoringSSL at gRPC 1.82.1's tested commits (ADR-0032/0027)
#   * Botan    3.12.0     — cryptographic primitives (https://botan.randombit.net)
#   * uuidv7-h 0.1.6      — UUIDv7 generation (https://github.com/LiosK/uuidv7-h)
#   * etc      0.2.0      — foundation modules (https://github.com/locumipsum/etc)
include(cmake/dependencies.cmake)

# ------------------------------------------------------------------------------
# Subdirectories
# ------------------------------------------------------------------------------
# Reusable libraries are configured before the optional command targets that
# consume them.
add_subdirectory(src/lib)
add_subdirectory(src/cmd)

include(cmake/architecture.cmake)
# ADR-0053 gives `centurion::host` its first production consumer, so the library
# is no longer reachable only from tests and the claim that it stays host-side
# needs enforcing rather than observing. The host library links
# `centurion::extension` deliberately (ADR-0046's process attestation), which is
# itself a declared client-execution target, so an edge from the CLI or the
# protocol client to the host would drag a daemon execution component into a
# client -- exactly what ADR-0042 forbids. The rule above would catch that only
# through the `extension` hop; naming the host library directly makes the
# diagnostic say what actually went wrong. `tests/architecture`'s
# `client-to-host` and `cli-to-host` cases are its positive controls.
#
# Asserted BEFORE the ADR-0010 rule deliberately. On the real target graph the
# ADR-0010 rule would also reject the edge, but only through the `extension`
# hop, and the diagnostic would name a dependency the author never wrote. First
# failure wins, so ordering is what decides which diagnostic an author reads.
centurion_assert_link_closure_excludes(
  RULE "protocol-client target depends on the host lifecycle library"
  TARGETS centurion_client
  FORBIDDEN centurion::host)

# Gated on the option that *builds* the target, never on `if(TARGET ...)`. The
# difference matters: a `if(TARGET)` guard silently skips the rule the day the
# target is renamed, which is exactly the "passes because it resolved nothing"
# failure this milestone is guarding against. Keyed to the option, a configure
# that builds the CLI always runs the rule, and the function's own missing-target
# FATAL_ERROR fires if the name ever stops resolving. The protocol client is not
# gated because nothing turns it off.
if(CENTURION_BUILD_CLI)
  centurion_assert_link_closure_excludes(
    RULE "CLI target depends on the host lifecycle library"
    TARGETS centurion-cli
    FORBIDDEN centurion::host)
endif()

centurion_assert_target_architecture(
  SHARED_DIRECTORY "${CENTURION_SOURCE_ROOT}/src/lib"
  CLI_DIRECTORY "${CENTURION_SOURCE_ROOT}/src/cmd/cli"
  DAEMON_DIRECTORY "${CENTURION_SOURCE_ROOT}/src/cmd/daemon"
  CLIENT_LIBRARY_DIRECTORY "${CENTURION_SOURCE_ROOT}/src/lib/client"
  CLIENT_EXECUTION_TARGETS centurion::store centurion::workflow
                           centurion::model centurion::activity centurion::extension)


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
message(STATUS "  Runtime migrations ... ${CENTURION_MIGRATIONS_PATH}")
message(STATUS "  Warnings as errors ... ${CENTURION_WARNINGS_AS_ERRORS}")
message(STATUS "  Sanitizer ............ ${CENTURION_SANITIZER}")
