add_library(centurion_store INTERFACE)
add_library(centurion_workflow INTERFACE)
add_library(centurion_model INTERFACE)
add_library(centurion_activity INTERFACE)
add_library(centurion_host INTERFACE)
add_library(shared_bridge INTERFACE)
add_library(shared_root INTERFACE)

# The integration-facing target whose whole claim is that it cannot reach the
# host retirement library. The case wires the forbidden edge one hop away, so
# the control proves the guard walks a closure rather than only a direct link.
add_library(liveness_bridge INTERFACE)
add_library(liveness_surface_tests INTERFACE)

if(ARCHITECTURE_CASE STREQUAL "liveness-to-host")
  target_link_libraries(liveness_bridge INTERFACE
                        "$<BUILD_INTERFACE:centurion_host>")
  target_link_libraries(liveness_surface_tests INTERFACE liveness_bridge)
endif()

if(ARCHITECTURE_CASE STREQUAL "shared-to-command")
  target_link_libraries(shared_bridge INTERFACE "$<BUILD_INTERFACE:cli_private>")
  target_link_libraries(shared_root INTERFACE shared_bridge)
endif()

add_subdirectory(client)
