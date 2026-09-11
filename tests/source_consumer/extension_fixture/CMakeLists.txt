cmake_minimum_required(VERSION 4.3)

# This must be set before this consumer enables C++: Centurion's public module
# file sets require the same CMake import-std gate as the shipped sources.
if(CMAKE_VERSION VERSION_LESS 4.4)
  set(CMAKE_EXPERIMENTAL_CXX_IMPORT_STD "451f2fe2-a8a2-47c3-bc32-94786d8fc91b")
else()
  set(CMAKE_EXPERIMENTAL_CXX_IMPORT_STD "f35a9ac6-8463-4d38-8eec-5d6008153e7d")
endif()

project(centurion_extension_consumer LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 26)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# The consuming superproject owns the compatible foundation stack; Centurion
# reuses these targets rather than composing a second one.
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

# Neither stock command application may be configured into a library consumer's
# build, and neither may their command-application-private modules.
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
    message(FATAL_ERROR "Extension consumer unexpectedly configured stock command target: ${stock_command_target}")
  endif()
endforeach()

# ------------------------------------------------------------------------------
# The consumer's thin host: the public runtime plus the public extension
# contract, and `centurion::store` for host-installed bundle admission.
#
# `centurion::store` is named here deliberately rather than relied on
# transitively: installing a workflow bundle is a host-process capability with
# no RPC (ADR-0047), and today it is reachable only through the store target.
# That is a gap between "public runtime/client/extension targets" and the
# surface a host actually needs -- recorded in docs/library-consumption.md
# rather than papered over by leaning on `centurion::runtime`'s public link
# closure.
# ------------------------------------------------------------------------------
add_executable(centurion-consumer-host host_main.cpp)
set_target_properties(centurion-consumer-host PROPERTIES CXX_MODULE_STD ON)
target_link_libraries(centurion-consumer-host PRIVATE centurion::runtime centurion::extension centurion::store)

# ------------------------------------------------------------------------------
# The consumer's caller: one target, and it is not an execution component.
# ------------------------------------------------------------------------------
add_executable(centurion-consumer-client client_main.cpp)
set_target_properties(centurion-consumer-client PROPERTIES CXX_MODULE_STD ON)
target_link_libraries(centurion-consumer-client PRIVATE centurion::client)

# The caller links no execution component. `cmake/architecture.cmake` proves
# that for `centurion::client` itself; this proves the property survives into a
# consumer's *own* executable, which is where a consumer would notice a
# regression. The walk below is the consumer's own code on purpose: it must not
# depend on a Centurion-private CMake helper to check a Centurion boundary.
function(consumer_transitive_link_closure target output_variable)
  set(pending "${target}")
  set(seen "")
  while(pending)
    list(POP_FRONT pending current)
    if(NOT TARGET "${current}" OR "${current}" IN_LIST seen)
      continue()
    endif()
    get_target_property(aliased "${current}" ALIASED_TARGET)
    if(aliased)
      list(APPEND pending "${aliased}")
      continue()
    endif()
    list(APPEND seen "${current}")
    foreach(property IN ITEMS LINK_LIBRARIES INTERFACE_LINK_LIBRARIES)
      get_target_property(linked "${current}" ${property})
      if(linked)
        foreach(dependency IN LISTS linked)
          # Drop generator expressions and non-target entries; neither can name
          # a Centurion execution component by itself.
          if(NOT dependency MATCHES "^\\$<" AND TARGET "${dependency}")
            list(APPEND pending "${dependency}")
          endif()
        endforeach()
      endif()
    endforeach()
  endwhile()
  set(${output_variable} "${seen}" PARENT_SCOPE)
endfunction()

consumer_transitive_link_closure(centurion-consumer-client consumer_client_closure)
# Guard the guard: a walk that found nothing would vacuously pass every check
# below, which is how a structural assertion silently stops asserting.
if(NOT "centurion_client" IN_LIST consumer_client_closure)
  message(FATAL_ERROR "Consumer link-closure walk did not even find centurion_client; it is proving nothing")
endif()
foreach(execution_target IN ITEMS centurion_store centurion_workflow centurion_model centurion_activity
                                  centurion_extension centurion_runtime centurion_lua centurion_daemon_service)
  if("${execution_target}" IN_LIST consumer_client_closure)
    message(FATAL_ERROR "Consumer client acquired an execution dependency: ${execution_target}")
  endif()
endforeach()

# The same walk states positively what the host is allowed to reach, so a new
# public dependency edge into command-application code cannot arrive unnoticed.
consumer_transitive_link_closure(centurion-consumer-host consumer_host_closure)
foreach(command_target IN ITEMS centuriond centurion-cli centurion_cli_app centurion_daemon_healthcheck)
  if("${command_target}" IN_LIST consumer_host_closure)
    message(FATAL_ERROR "Consumer host acquired a command-application dependency: ${command_target}")
  endif()
endforeach()

# ------------------------------------------------------------------------------
# Negative case: command-application-private policy must stay unreachable.
#
# This target is EXCLUDE_FROM_ALL and is expected to FAIL to build; the driving
# scenario builds it deliberately and asserts both that it failed and that it
# failed naming `centurion.daemon.config`. It lives in this build tree rather
# than a project of its own so the proof costs one extra translation unit
# instead of a second full Centurion build -- and so it is checked against the
# exact same module graph the working consumer above compiled against, which is
# what makes "unreachable" mean anything.
# ------------------------------------------------------------------------------
add_executable(centurion-consumer-private-module EXCLUDE_FROM_ALL private_module_main.cpp)
set_target_properties(centurion-consumer-private-module PROPERTIES CXX_MODULE_STD ON)
target_link_libraries(centurion-consumer-private-module PRIVATE centurion::runtime centurion::extension
                                                                centurion::store centurion::client)
