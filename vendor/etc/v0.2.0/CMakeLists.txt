cmake_minimum_required(VERSION 4.3)

# When consumed as a subdirectory, the parent project provides the toolchain,
# `import std;` opt-in, and all dependencies; only the library targets are added.
if(NOT CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
  add_subdirectory(src)
  return()
endif()

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS ON)

# `import std;` is experimental: the opt-in UUID is tied to the CMake minor
# release. Bump this block alongside CMake upgrades.
if(CMAKE_VERSION VERSION_LESS 4.4)
  set(CMAKE_EXPERIMENTAL_CXX_IMPORT_STD
      "451f2fe2-a8a2-47c3-bc32-94786d8fc91b") # CMake 4.3.x
elseif(CMAKE_VERSION VERSION_LESS 4.5)
  set(CMAKE_EXPERIMENTAL_CXX_IMPORT_STD
      "f35a9ac6-8463-4d38-8eec-5d6008153e7d") # CMake 4.4.x
else()
  message(FATAL_ERROR "Unsupported CMake ${CMAKE_VERSION}: add its CMAKE_EXPERIMENTAL_CXX_IMPORT_STD UUID above.")
endif()

project(etc LANGUAGES CXX)

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(ETC_ENABLE_SANITIZERS "Enable the ETC_SANITIZER_SET sanitizers" OFF)
option(ETC_ENABLE_FUZZERS "Enable the libFuzzer token-parser harness" OFF)
# The concrete `-fsanitize=` list applied when ETC_ENABLE_SANITIZERS is ON. The
# `asan` preset keeps the combined address+undefined default; the `ubsan`
# preset narrows this to `undefined` alone so UB is exercised as an isolated,
# faster gate that no ASan interception can mask.
set(ETC_SANITIZER_SET
    "address,undefined"
    CACHE STRING "Sanitizers enabled when ETC_ENABLE_SANITIZERS is ON")

if(ETC_ENABLE_SANITIZERS)
  # Applied globally (vendored dependencies included) so every object in a
  # sanitized build carries the same instrumentation.
  add_compile_options(-fsanitize=${ETC_SANITIZER_SET} -fno-omit-frame-pointer)
  add_link_options(-fsanitize=${ETC_SANITIZER_SET})
endif()

option(ETC_ENABLE_COVERAGE "Instrument for llvm-cov source-based coverage" OFF)

if(ETC_ENABLE_COVERAGE)
  # Source-based coverage, so a gap analysis reads real executed-region data
  # instead of a reviewer's guess about which branches a suite reaches. Applied
  # globally for the same reason the sanitizer flags are: every object must
  # agree on the instrumentation. Report with `cmake/coverage.sh`.
  add_compile_options(-fprofile-instr-generate -fcoverage-mapping)
  add_link_options(-fprofile-instr-generate)
endif()

set(CPM_DOWNLOAD_VERSION 0.40.8)
set(CPM_DOWNLOAD_LOCATION "${CMAKE_BINARY_DIR}/cmake/CPM_${CPM_DOWNLOAD_VERSION}.cmake")

if(NOT EXISTS ${CPM_DOWNLOAD_LOCATION})
  file(DOWNLOAD
    https://github.com/cpm-cmake/CPM.cmake/releases/download/v${CPM_DOWNLOAD_VERSION}/CPM.cmake
    ${CPM_DOWNLOAD_LOCATION}
  )
endif()

set(CPM_SOURCE_CACHE "${CMAKE_SOURCE_DIR}/vendor")

include(${CPM_DOWNLOAD_LOCATION})

# Dependencies are pinned release archives (URL + SHA256), never git trees.

# simdjson — SIMD-accelerated JSON parsing; implementation detail of etc.config.
CPMAddPackage(
  NAME simdjson
  VERSION 4.6.4
  URL https://github.com/simdjson/simdjson/archive/refs/tags/v4.6.4.tar.gz
  URL_HASH SHA256=b091107844fe928158c5c2265c20360fff312889ddf7ebc4528a0f0f8f2ff9cd
  EXCLUDE_FROM_ALL YES
  SYSTEM YES
  OPTIONS
    "SIMDJSON_DEVELOPER_MODE OFF"
    "BUILD_SHARED_LIBS OFF")

# spdlog — fast logging; implementation detail of etc.log.
CPMAddPackage(
  NAME spdlog
  VERSION 1.17.0
  URL https://github.com/gabime/spdlog/archive/refs/tags/v1.17.0.tar.gz
  URL_HASH SHA256=d8862955c6d74e5846b3f580b1605d2428b11d97a410d86e2fb13e857cd3a744
  EXCLUDE_FROM_ALL YES
  SYSTEM YES
  OPTIONS
    "SPDLOG_BUILD_EXAMPLE OFF"
    "SPDLOG_BUILD_TESTS OFF"
    "SPDLOG_INSTALL OFF"
    "SPDLOG_BUILD_PIC ON")

# Catch2 — test framework.
CPMAddPackage(
  NAME Catch2
  VERSION 3.15.0
  URL https://github.com/catchorg/Catch2/archive/refs/tags/v3.15.0.tar.gz
  URL_HASH SHA256=9650c55e497759cc39b977e45524bc8acb15256061c112080916ab6cb0b1ea66
  EXCLUDE_FROM_ALL YES
  SYSTEM YES
  OPTIONS
    "CATCH_BUILD_TESTING OFF"
    "CATCH_BUILD_EXAMPLES OFF"
    "CATCH_BUILD_EXTRA_TESTS OFF"
    "CATCH_BUILD_FUZZERS OFF")

enable_testing()

add_subdirectory(src)
add_subdirectory(tests)
