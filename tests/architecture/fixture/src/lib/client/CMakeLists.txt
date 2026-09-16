add_library(client_bridge INTERFACE)
add_library(client_root INTERFACE)

# Named for the real target so the diagnostic the check asserts is the
# diagnostic the real guard emits, rather than a fixture-shaped paraphrase.
add_library(centurion_client INTERFACE)

if(ARCHITECTURE_CASE STREQUAL "client-to-host")
  target_link_libraries(client_bridge INTERFACE
                        "$<BUILD_INTERFACE:centurion_host>")
  target_link_libraries(centurion_client INTERFACE client_bridge)
endif()

if(ARCHITECTURE_CASE MATCHES "^client-to-(store|workflow|model|activity)$")
  set(execution_target "centurion_${CMAKE_MATCH_1}")
  add_library(client_execution_alias ALIAS "${execution_target}")
  target_link_libraries(client_bridge INTERFACE
                        "$<BUILD_INTERFACE:client_execution_alias>")
  target_link_libraries(client_root INTERFACE client_bridge)
endif()
