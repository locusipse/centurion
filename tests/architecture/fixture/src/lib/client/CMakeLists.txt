add_library(client_bridge INTERFACE)
add_library(client_root INTERFACE)

if(ARCHITECTURE_CASE MATCHES "^client-to-(store|workflow|model|activity)$")
  set(execution_target "centurion_${CMAKE_MATCH_1}")
  add_library(client_execution_alias ALIAS "${execution_target}")
  target_link_libraries(client_bridge INTERFACE
                        "$<BUILD_INTERFACE:client_execution_alias>")
  target_link_libraries(client_root INTERFACE client_bridge)
endif()
