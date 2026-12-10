cmake_minimum_required(VERSION 4.5)

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_BINARY_DIR)
  message(FATAL_ERROR "In-source builds are not supported. Use a preset: cmake --preset debug")
endif()

# Must precede project() so the C++ compiler is detected with std-module support.
include(cmake/import-std-gate.cmake)

project(centurion
  VERSION 0.2.0
  DESCRIPTION "Agent-facing harness substrate: agent loops as Lua workflows on centurion-engine"
  LANGUAGES C CXX)

if(NOT CMAKE_CXX_COMPILER_ID STREQUAL "Clang" OR CMAKE_CXX_COMPILER_VERSION VERSION_LESS CENTURION_LLVM_MIN_MAJOR)
  message(FATAL_ERROR
    "centurion requires LLVM clang ${CENTURION_LLVM_MIN_MAJOR}+ selected by cmake/llvm-toolchain.cmake; "
    "got ${CMAKE_CXX_COMPILER_ID} ${CMAKE_CXX_COMPILER_VERSION}. Configure through a preset.")
endif()

# CMake 4.5 reports a toolchain that cannot provide `import std` through this message.
if(CMAKE_CXX_COMPILER_IMPORT_STD_ERROR_MESSAGE)
  message(FATAL_ERROR "${CMAKE_CXX_COMPILER} cannot provide `import std`: ${CMAKE_CXX_COMPILER_IMPORT_STD_ERROR_MESSAGE}")
endif()

include(CTest)
include(cmake/dependencies.cmake)
include(cmake/architecture.cmake)
include(cmake/targets.cmake)
include(cmake/lint.cmake)

# centurion-engine, from the git submodule at extern/centurion-engine (ADR-0058, docs/engine.md). Its
# sanitizer follows this build's; only the engine targets linked here are built.
set(CENTURION_ENGINE_SANITIZER "${CENTURION_SANITIZER}" CACHE STRING "" FORCE)
add_subdirectory(extern/centurion-engine EXCLUDE_FROM_ALL SYSTEM)

# ADR-0073 starts with the arm64 macOS session backend. Use the configured target architecture when present.
set(_centurion_session_supported OFF)
if(CMAKE_SYSTEM_NAME STREQUAL "Darwin")
  if(CMAKE_OSX_ARCHITECTURES)
    set(_centurion_session_arch "${CMAKE_OSX_ARCHITECTURES}")
  else()
    set(_centurion_session_arch "${CMAKE_SYSTEM_PROCESSOR}")
  endif()
  if(_centurion_session_arch STREQUAL "arm64")
    set(_centurion_session_supported ON)
  endif()
endif()
option(CENTURION_IMPULSOR_SESSION "Build with the local Impulsor session library" ${_centurion_session_supported})
if(CENTURION_IMPULSOR_SESSION)
  if(NOT _centurion_session_supported)
    message(FATAL_ERROR "CENTURION_IMPULSOR_SESSION requires an arm64 macOS target")
  endif()
  if(NOT EXISTS "${PROJECT_SOURCE_DIR}/extern/impulsor/CMakeLists.txt")
    message(FATAL_ERROR "Initialize Impulsor with git submodule update --init extern/impulsor")
  endif()
  block()
    set(IMPULSOR_LIBRARY_ONLY ON)
    set(IMPULSOR_VT ON)
    set(IMPULSOR_SANITIZER "${CENTURION_SANITIZER}")
    add_subdirectory(extern/impulsor EXCLUDE_FROM_ALL SYSTEM)
  endblock()
endif()

add_subdirectory(src)

# The ADR ratification convention (docs/adr/README.md), checked as tests.
if(BUILD_TESTING)
  add_test(NAME centurion.docs.adr-ratification
           COMMAND "${PROJECT_SOURCE_DIR}/scripts/check-adr-ratification.sh"
           WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}")
  add_test(NAME centurion.docs.adr-ratification.self-test
           COMMAND "${PROJECT_SOURCE_DIR}/scripts/check-adr-ratification.sh" --self-test
           WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}")
  set_tests_properties(centurion.docs.adr-ratification centurion.docs.adr-ratification.self-test
                       PROPERTIES LABELS "docs")

  # The engine boundary (ADR-0084, ADR-0094): the store, the registrations the engine sees and the commands keep the
  # application's data and words out of the engine. The self-test plants each violation.
  add_test(NAME centurion.docs.boundary
           COMMAND python3 "${PROJECT_SOURCE_DIR}/scripts/check-boundary.py" --root "${PROJECT_SOURCE_DIR}"
           WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}")
  add_test(NAME centurion.docs.boundary.self-test
           COMMAND python3 "${PROJECT_SOURCE_DIR}/scripts/test-boundary.py"
           WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}")
  set_tests_properties(centurion.docs.boundary centurion.docs.boundary.self-test PROPERTIES LABELS "docs")
endif()

centurion_check_architecture()
centurion_write_test_manifest()
