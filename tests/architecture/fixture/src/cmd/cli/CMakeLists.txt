add_library(cli_bridge INTERFACE)
add_library(cli_client INTERFACE)
add_library(cli_private INTERFACE)

# Named for the real executable, for the same reason `centurion_client` is.
add_library(centurion-cli INTERFACE)

if(ARCHITECTURE_CASE STREQUAL "cli-to-host")
  target_link_libraries(cli_bridge INTERFACE
                        "$<BUILD_INTERFACE:centurion_host>")
  target_link_libraries(centurion-cli INTERFACE cli_bridge)
endif()

if(ARCHITECTURE_CASE STREQUAL "cli-to-daemon")
  target_link_libraries(cli_bridge INTERFACE
                        "$<BUILD_INTERFACE:daemon_private>")
  target_link_libraries(cli_client INTERFACE cli_bridge)
elseif(ARCHITECTURE_CASE MATCHES "^cli-to-(store|workflow|model|activity)$")
  set(execution_target "centurion_${CMAKE_MATCH_1}")
  add_library(execution_alias ALIAS "${execution_target}")
  target_link_libraries(cli_bridge INTERFACE
                        "$<BUILD_INTERFACE:execution_alias>")
  target_link_libraries(cli_client INTERFACE cli_bridge)
endif()
