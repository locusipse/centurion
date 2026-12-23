cmake_minimum_required(VERSION 4.5)

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_BINARY_DIR)
  message(FATAL_ERROR "In-source builds are not supported. Use a preset: cmake --preset debug")
endif()

# Must precede project() so the C++ compiler is detected with std-module support.
include(cmake/import-std-gate.cmake)

project(centurion
  VERSION 0.3.0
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
include(cmake/libcurl.cmake)
include(cmake/architecture.cmake)
include(cmake/targets.cmake)
include(cmake/lint.cmake)

# centurion-engine, from the git submodule at extern/centurion-engine (docs/engine.md). Its
# sanitizer follows this build's; only the engine targets linked here are built.
set(CENTURION_ENGINE_SANITIZER "${CENTURION_SANITIZER}" CACHE STRING "" FORCE)
add_subdirectory(extern/centurion-engine EXCLUDE_FROM_ALL SYSTEM)

# The session backend starts with arm64 macOS. Use the configured target architecture when present.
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

# The plugin ships with the programs: `cmake --install` puts the marketplace file and plugins/centurion under
# share/centurion/, without the translator's tests and fixtures, and without the comparison check (compare.py and its
# fixture repository and scripts), which the maintainers run from a checkout. The marketplace file's "./plugins/centurion" source is
# relative to the directory that holds `.claude-plugin/`, which is share/centurion here as it is the repository root in a
# checkout, so the file is installed as it is.
install(DIRECTORY plugins/centurion/
        DESTINATION share/centurion/plugins/centurion
        PATTERN "test_*.py" EXCLUDE
        PATTERN "fixtures" EXCLUDE
        PATTERN "compare" EXCLUDE
        PATTERN "compare.py" EXCLUDE
        PATTERN "__pycache__" EXCLUDE
        PATTERN "*.pyc" EXCLUDE)
install(FILES .claude-plugin/marketplace.json
        DESTINATION share/centurion/.claude-plugin)

# The programs carry the licence notices of the code they link: the engine's packages (cmake/licenses.cmake), and
# Impulsor's below.
include(cmake/licenses.cmake)

# A binary linked with the local session library carries Impulsor's licence notices (docs/impulsor.md). Impulsor is
# added EXCLUDE_FROM_ALL, so CMake skips its install rules when installing this project. Run its install script for
# the terminal-licenses component into share/impulsor, a directory of its own beside the plugin's share/centurion;
# the notices land under share/impulsor/licenses/.
if(CENTURION_IMPULSOR_SESSION)
  install(CODE "
    execute_process(
      COMMAND \"${CMAKE_COMMAND}\" --install \"${CMAKE_BINARY_DIR}/extern/impulsor\"
              --component terminal-licenses --prefix \"\${CMAKE_INSTALL_PREFIX}/share/impulsor\"
      COMMAND_ERROR_IS_FATAL ANY)
  ")
endif()

if(BUILD_TESTING)
  # The engine boundary: the store, the registrations the engine sees and the commands keep the
  # application's data and words out of the engine. The self-test plants each violation.
  add_test(NAME centurion.docs.boundary
           COMMAND python3 "${PROJECT_SOURCE_DIR}/scripts/check-boundary.py" --root "${PROJECT_SOURCE_DIR}"
           WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}")
  add_test(NAME centurion.docs.boundary.self-test
           COMMAND python3 "${PROJECT_SOURCE_DIR}/scripts/test-boundary.py"
           WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}")
  # The Claude Code live check's comparison, with no model call.
  add_test(NAME centurion.docs.live-check-claude.self-test
           COMMAND python3 "${PROJECT_SOURCE_DIR}/scripts/live-check-claude/test_compare.py"
           WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}")
  # The toolchain's link flags for a Linux static runtime and for macOS, against a fake LLVM installation.
  add_test(NAME centurion.docs.llvm-toolchain
           COMMAND "${CMAKE_COMMAND}" "-DWORK_DIR=${PROJECT_BINARY_DIR}/llvm-toolchain-test"
                   -P "${PROJECT_SOURCE_DIR}/scripts/test-llvm-toolchain.cmake")
  # The architecture check's self-test: each forbidden dependency, linked through the alias consumers use.
  add_test(NAME centurion.docs.architecture.self-test
           COMMAND "${CMAKE_COMMAND}" "-DWORK_DIR=${PROJECT_BINARY_DIR}/architecture-test"
                   -P "${PROJECT_SOURCE_DIR}/scripts/test-architecture.cmake")
  set_tests_properties(centurion.docs.boundary centurion.docs.boundary.self-test
                       centurion.docs.live-check-claude.self-test centurion.docs.llvm-toolchain
                       centurion.docs.architecture.self-test
                       PROPERTIES LABELS "docs")
endif()

centurion_check_architecture()
centurion_write_test_manifest()
