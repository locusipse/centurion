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

centurion_assert_link_closure_excludes(
  RULE "integration-facing target depends on the host retirement library"
  TARGETS liveness_surface_tests
  FORBIDDEN centurion_host)

# ADR-0053's controls. The forbidden edge is wired one hop away in each case, so
# each proves the guard walks a closure rather than only a direct link, and each
# names a target that exists in the fixture -- a guard that passes because it
# resolved no target is not evidence, which is the failure mode a typo'd module
# name produced before.
centurion_assert_link_closure_excludes(
  RULE "protocol-client target depends on the host lifecycle library"
  TARGETS centurion_client
  FORBIDDEN centurion_host)

centurion_assert_link_closure_excludes(
  RULE "CLI target depends on the host lifecycle library"
  TARGETS centurion-cli
  FORBIDDEN centurion_host)
