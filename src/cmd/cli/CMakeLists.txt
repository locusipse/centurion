# ------------------------------------------------------------------------------
# centurion — the terminal client / CLI
# ------------------------------------------------------------------------------
# One target per layer of docs/cli-architecture.md. The split is what makes the
# layering enforceable rather than advisory: Protobuf and gRPC are PRIVATE to
# centurion_cli_engine, so no presentation target can see a wire type even by
# accident. `centurion::cli_app` remains the aggregate the executable and the
# test target consume.
add_library(centurion_cli_engine STATIC)
add_library(centurion_cli_repl STATIC)
add_library(centurion_cli_tui STATIC)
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

# ------------------------------------------------------------------------------
# engine — daemon-derived state and, beneath it, the wire adapters.
#
# `local_controls.cppm` lives here rather than with a front end because the
# console controller consumes it to recognise client-local detach input before
# anything reaches the daemon; both presentation layers get it transitively.
# ------------------------------------------------------------------------------
target_sources(
  centurion_cli_engine
  PRIVATE engine/console_controller.cpp engine/engine.cpp engine/ingress.cpp
          engine/linked_run_observers.cpp
          engine/transport/console_ingress.cpp engine/transport/grpc_ingress.cpp
          engine/transport/tcp_ingress.cpp
  PUBLIC FILE_SET CXX_MODULES FILES engine/console_controller.cppm engine/engine.cppm
         engine/linked_run_observers.cppm local_controls.cppm
  PUBLIC FILE_SET HEADERS BASE_DIRS "${CMAKE_CURRENT_SOURCE_DIR}" FILES
         engine/ingress.hpp
         engine/transport/console_ingress.hpp
         engine/transport/grpc_ingress.hpp
         engine/transport/tcp_ingress.hpp)

# A file set's base directories may not nest, so the header set roots at the CLI
# directory and the two layer directories are added as include roots separately.
# This keeps the exceptional private headers resolving by bare name.
#
# The transport headers stay PUBLIC only because tests/cli still includes them
# directly; they carry no Protobuf type, so a presentation layer that included
# one would still not link the wire runtime. Narrowing them to PRIVATE waits on
# the test-seam slice.
target_include_directories(
  centurion_cli_engine PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/engine"
                              "${CMAKE_CURRENT_SOURCE_DIR}/engine/transport")

set_target_properties(centurion_cli_engine PROPERTIES CXX_MODULE_STD ON)

# engine/ingress.cpp and the engine/transport/ units are plain (non-module)
# translation units that define the CLI error surface and the wire adapters
# respectively; none of them may consume the std module.
set_source_files_properties(
  engine/ingress.cpp engine/transport/console_ingress.cpp engine/transport/grpc_ingress.cpp
  engine/transport/tcp_ingress.cpp PROPERTIES CXX_MODULE_STD OFF)

# Protobuf and gRPC are PRIVATE here and nowhere else in the CLI. This is the
# enforceable half of the layering: a presentation target cannot acquire a wire
# dependency without editing this line.
target_link_libraries(
  centurion_cli_engine
  PRIVATE centurion_protocol_generated centurion_cli_grpc_generated grpc++
  PUBLIC centurion::async
         centurion::config
         centurion::crypto
         centurion::identity
         centurion::options
         centurion::warnings)

# ------------------------------------------------------------------------------
# repl / tui — presentation layers over the engine.
# ------------------------------------------------------------------------------
target_sources(
  centurion_cli_repl
  PRIVATE repl/repl.cpp
  PUBLIC FILE_SET CXX_MODULES FILES repl/repl.cppm)

set_target_properties(centurion_cli_repl PROPERTIES CXX_MODULE_STD ON)

target_link_libraries(centurion_cli_repl PUBLIC centurion_cli_engine centurion::options
                                                centurion::warnings)

target_sources(
  centurion_cli_tui
  PRIVATE tui/tui_controls.cpp tui/tui_runtime.cpp tui/tui_state.cpp tui/tui_theme.cpp
          tui/tui_view.cpp
  PUBLIC FILE_SET CXX_MODULES FILES tui/tui_controls.cppm tui/tui_runtime.cppm
         tui/tui_state.cppm tui/tui_theme.cppm tui/tui_view.cppm)

set_target_properties(centurion_cli_tui PROPERTIES CXX_MODULE_STD ON)

target_link_libraries(
  centurion_cli_tui
  PRIVATE ftxui::component
  PUBLIC centurion_cli_engine centurion::options centurion::warnings)

# ------------------------------------------------------------------------------
# command — argument parsing, one-shot verb formatting, and the exit-code table.
# ------------------------------------------------------------------------------
target_sources(
  centurion_cli_app
  PRIVATE command/app.cpp
  PUBLIC FILE_SET CXX_MODULES FILES command/app.cppm)

set_target_properties(centurion_cli_app PROPERTIES CXX_MODULE_STD ON)

target_link_libraries(
  centurion_cli_app
  PRIVATE etc::argpcli
  PUBLIC centurion_cli_engine
         centurion_cli_repl
         centurion_cli_tui
         centurion::options
         centurion::warnings)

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
