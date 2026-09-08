cmake_minimum_required(VERSION 4.3)

# This must be set before this consumer enables C++: Centurion's public module
# file sets require the same CMake import-std gate as the shipped sources.
if(CMAKE_VERSION VERSION_LESS 4.4)
  set(CMAKE_EXPERIMENTAL_CXX_IMPORT_STD "451f2fe2-a8a2-47c3-bc32-94786d8fc91b")
else()
  set(CMAKE_EXPERIMENTAL_CXX_IMPORT_STD "f35a9ac6-8463-4d38-8eec-5d6008153e7d")
endif()

project(centurion_source_consumer LANGUAGES CXX)

# Select the consumer's language mode before configuring either the compatible
# foundation targets or Centurion. This keeps every source-built C++ module BMI
# in the public runtime graph on one language standard.
set(CMAKE_CXX_STANDARD 26)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Model the consuming superproject's ownership of the compatible logging and
# foundation module stack. Centurion must reuse these targets rather than add a
# second etc/spdlog/simdjson composition with independent module state.
set(SPDLOG_BUILD_EXAMPLE OFF CACHE BOOL "" FORCE)
set(SPDLOG_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(SPDLOG_INSTALL OFF CACHE BOOL "" FORCE)
set(SPDLOG_BUILD_PIC ON CACHE BOOL "" FORCE)
add_subdirectory("${CENTURION_SOURCE_DIR}/vendor/spdlog/f415" consumer-spdlog EXCLUDE_FROM_ALL)
set(SIMDJSON_DEVELOPER_MODE OFF CACHE BOOL "" FORCE)
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
add_subdirectory("${CENTURION_SOURCE_DIR}/vendor/simdjson/e2e5" consumer-simdjson EXCLUDE_FROM_ALL)
add_subdirectory("${CENTURION_SOURCE_DIR}/vendor/etc/v0.2.0" consumer-etc EXCLUDE_FROM_ALL)

set(CENTURION_BUILD_DAEMON OFF CACHE BOOL "" FORCE)
set(CENTURION_BUILD_CLI OFF CACHE BOOL "" FORCE)
set(BUILD_TESTING OFF CACHE BOOL "" FORCE)
set(CENTURION_MIGRATIONS_PATH "${CENTURION_MIGRATIONS_PATH}" CACHE PATH "" FORCE)

add_subdirectory("${CENTURION_SOURCE_DIR}" centurion)

foreach(
  stock_command_target
  IN ITEMS
           centuriond
           centurion-cli
           centurion_daemon_healthcheck
           centurion_daemon_workspace_tool_config
           centurion_cli_app
           centurion_cli_grpc_generated)
  if(TARGET "${stock_command_target}")
    message(FATAL_ERROR "Source consumer unexpectedly configured stock command target: ${stock_command_target}")
  endif()
endforeach()

if(NOT TARGET etc::error OR NOT TARGET etc::log OR NOT TARGET simdjson::simdjson OR NOT TARGET spdlog::spdlog)
  message(FATAL_ERROR "Consumer-owned compatible foundation targets were not retained")
endif()

add_executable(centurion-source-consumer main.cpp)
set_target_properties(centurion-source-consumer PROPERTIES CXX_MODULE_STD ON)
target_link_libraries(centurion-source-consumer PRIVATE centurion::runtime)
