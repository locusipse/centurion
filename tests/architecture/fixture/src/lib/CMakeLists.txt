add_library(centurion_store INTERFACE)
add_library(centurion_workflow INTERFACE)
add_library(centurion_model INTERFACE)
add_library(centurion_activity INTERFACE)
add_library(shared_bridge INTERFACE)
add_library(shared_root INTERFACE)

if(ARCHITECTURE_CASE STREQUAL "shared-to-command")
  target_link_libraries(shared_bridge INTERFACE "$<BUILD_INTERFACE:cli_private>")
  target_link_libraries(shared_root INTERFACE shared_bridge)
endif()

add_subdirectory(client)
