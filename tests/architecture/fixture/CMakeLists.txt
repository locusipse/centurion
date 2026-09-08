cmake_minimum_required(VERSION 4.3)
project(centurion_architecture_fixture LANGUAGES NONE)

add_subdirectory(src/lib)
add_subdirectory(src/cmd/daemon)
add_subdirectory(src/cmd/cli)

include("${ARCHITECTURE_MODULE}")
centurion_assert_target_architecture(
  SHARED_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/src/lib"
  CLI_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/src/cmd/cli"
  DAEMON_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/src/cmd/daemon"
  CLIENT_LIBRARY_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/src/lib/client"
  CLIENT_EXECUTION_TARGETS centurion_store centurion_workflow centurion_model
                           centurion_activity)
