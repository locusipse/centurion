# ------------------------------------------------------------------------------
# centurion::workspace_activity — `filesystem.workspace.read`, the stock
# read-files activity over registered workspaces (tech spec D11, task 6602).
# A thin descriptor over the daemon's handle-relative workspace_file_reader and
# the shared owner resolution in recorded_launch.
# ------------------------------------------------------------------------------
add_library(centurion_workspace_activity STATIC)
add_library(centurion::workspace_activity ALIAS centurion_workspace_activity)

target_sources(centurion_workspace_activity PUBLIC FILE_SET CXX_MODULES FILES workspace_activity.cppm)
target_sources(centurion_workspace_activity PRIVATE workspace_activity.cpp registration.cpp registry_bridge.cpp)

set_target_properties(centurion_workspace_activity PROPERTIES CXX_MODULE_STD ON)
target_include_directories(centurion_workspace_activity PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})

target_link_libraries(
  centurion_workspace_activity
  PUBLIC centurion::activity centurion::async centurion::extension centurion::store
  PRIVATE centurion::daemon_service centurion::recorded_launch centurion::crypto centurion::options centurion::warnings
          etc::json)
