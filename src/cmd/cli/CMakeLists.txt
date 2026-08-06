# ------------------------------------------------------------------------------
# centurion — the terminal client / CLI
# ------------------------------------------------------------------------------
add_library(centurion_cli_app STATIC)
add_library(centurion::cli_app ALIAS centurion_cli_app)

# CLI-private client stubs keep gRPC below the command boundary and reuse the
# command-neutral Protobuf messages. They do not depend on daemon-private
# listener targets (ADR-0010).
set(_cli_grpc_generated "${CMAKE_CURRENT_BINARY_DIR}/generated")
set(_cli_proto_root "${PROJECT_SOURCE_DIR}/protos")
set(_cli_grpc_sources)
set(_cli_grpc_outputs)
foreach(_service IN ITEMS run)
  add_custom_command(
    OUTPUT "${_cli_grpc_generated}/centurion/v1/${_service}.grpc.pb.cc"
           "${_cli_grpc_generated}/centurion/v1/${_service}.grpc.pb.h"
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${_cli_grpc_generated}"
    COMMAND
      "$<TARGET_FILE:protobuf::protoc>"
      "--proto_path=${_cli_proto_root}"
      "--proto_path=${protobuf_SOURCE_DIR}/src"
      "--grpc_out=${_cli_grpc_generated}"
      "--plugin=protoc-gen-grpc=$<TARGET_FILE:grpc_cpp_plugin>"
      "centurion/v1/${_service}.proto"
    WORKING_DIRECTORY "${_cli_proto_root}"
    DEPENDS protobuf::protoc grpc_cpp_plugin
            "${_cli_proto_root}/centurion/v1/${_service}.proto"
    COMMENT "Generating Centurion v1 ${_service} gRPC client stub"
    VERBATIM)
  list(APPEND _cli_grpc_sources
       "${_cli_grpc_generated}/centurion/v1/${_service}.grpc.pb.cc")
  list(APPEND _cli_grpc_outputs
       "${_cli_grpc_generated}/centurion/v1/${_service}.grpc.pb.cc"
       "${_cli_grpc_generated}/centurion/v1/${_service}.grpc.pb.h")
endforeach()

# Make the generated directory an AUTHORITATIVE output set: nothing may survive
# in it that the `foreach` above does not currently produce (task 5907).
#
# CMake drops a removed service's custom command on reconfigure but does not
# delete what that command already wrote. The orphaned header stays on disk and
# keeps satisfying `#include`s, because the directory is on the include path --
# and it is a SYSTEM include path, so `-Werror` never looks at it either. The
# result is invisible to every incremental build and surfaces only on a fresh
# configure, i.e. in CI or the linux-container* presets rather than in the
# author's tree.
#
# This is not hypothetical. Commit e0931aa9 narrowed this `foreach` to `run`,
# orphaning `generated/centurion/v1/artifact.grpc.pb.h`, which
# tests/cli/cli_tests.cpp still included. build-debug, test-debug (829/829) and
# build-asan were all green -- and all three were real runs against a stale
# header that no longer had a producer. Any `rm -rf build/debug` would have
# failed with "centurion/v1/artifact.grpc.pb.h file not found".
#
# Pruning here closes it structurally rather than by discipline: editing the
# generator list edits this file, Ninja re-runs configure when this file
# changes, and the prune runs on every configure. So the tree an incremental
# build sees converges on the tree a fresh configure would produce, which is the
# property e0931aa9 lacked.
if(EXISTS "${_cli_grpc_generated}")
  file(GLOB_RECURSE _cli_grpc_present "${_cli_grpc_generated}/*")
  foreach(_present IN LISTS _cli_grpc_present)
    if(NOT "${_present}" IN_LIST _cli_grpc_outputs)
      message(STATUS "Removing orphaned CLI gRPC stub with no generator: ${_present}")
      file(REMOVE "${_present}")
    endif()
  endforeach()
endif()

add_library(centurion_cli_grpc_generated STATIC ${_cli_grpc_sources})
target_include_directories(centurion_cli_grpc_generated SYSTEM
                           PUBLIC "${_cli_grpc_generated}")
target_link_libraries(centurion_cli_grpc_generated
                      PUBLIC grpc++ centurion_protocol_generated)

target_sources(
  centurion_cli_app
  PRIVATE app.cpp console_controller.cpp console_ingress.cpp grpc_ingress.cpp ingress.cpp
          linked_run_observers.cpp repl.cpp tcp_ingress.cpp tui_controls.cpp
          tui_runtime.cpp tui_state.cpp tui_theme.cpp tui_view.cpp
  PUBLIC FILE_SET CXX_MODULES FILES app.cppm console_controller.cppm
         linked_run_observers.cppm local_controls.cppm repl.cppm
         tui_controls.cppm tui_runtime.cppm tui_state.cppm tui_theme.cppm tui_view.cppm
  PUBLIC FILE_SET HEADERS BASE_DIRS "${CMAKE_CURRENT_SOURCE_DIR}" FILES
         console_ingress.hpp grpc_ingress.hpp ingress.hpp tcp_ingress.hpp)

# Opt this target into `import std;` (experimental gate set in the top-level
# CMakeLists.txt). Scoped here rather than globally so third-party libs aren't
# forced to consume the std module.
set_target_properties(centurion_cli_app PROPERTIES CXX_MODULE_STD ON)

# ingress.cpp / tcp_ingress.cpp are plain (non-module) translation units that
# define the CLI error surface and loopback TCP transport respectively; neither
# may consume the std module.
set_source_files_properties(console_ingress.cpp grpc_ingress.cpp ingress.cpp tcp_ingress.cpp
                            PROPERTIES CXX_MODULE_STD OFF)

target_link_libraries(
  centurion_cli_app
  PRIVATE centurion_protocol_generated centurion_cli_grpc_generated grpc++
          etc::argpcli
          centurion::async
          centurion::config
          centurion::crypto
          centurion::identity
          centurion::options
          centurion::warnings
          ftxui::component)

add_executable(centurion-cli main.cpp)

target_link_libraries(
  centurion-cli
  PRIVATE centurion::cli_app
          centurion::options
          centurion::warnings)

# The binary is invoked as `centurion`, the project is also `centurion`,
# so name the target distinctly but ship the friendly command name.
set_target_properties(centurion-cli PROPERTIES OUTPUT_NAME centurion)

install(TARGETS centurion-cli RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
