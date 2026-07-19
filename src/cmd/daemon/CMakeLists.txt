# ------------------------------------------------------------------------------
# centuriond — the workflow agent runner daemon
# ------------------------------------------------------------------------------
add_library(centurion_daemon_service STATIC)
add_library(centurion::daemon_service ALIAS centurion_daemon_service)

# Generated Protobuf parsing headers do not compile in a Clang module interface
# with the pinned toolchain. Keep this generated-type boundary as the narrow
# header exception documented by the project style guide.
target_sources(
  centurion_daemon_service
  PRIVATE agent_service.cpp chat_prerequisites.cpp console_command.cpp console_engine.cpp console_service.cpp interaction_console_bridge.cpp interaction_service.cpp model_qualification.cpp model_refresh.cpp model_tool_protocol.cpp rpc_semantics.cpp run_control_console_bridge.cpp run_service.cpp tcp_listener.cpp workspace_read.cpp workspace_service.cpp
  PUBLIC FILE_SET CXX_MODULES FILES bounded_stream.cppm model_adapter_profiles.cppm model_catalog_subscription.cppm model_compatibility_contract.cppm model_qualification.cppm model_refresh.cppm model_tool_protocol.cppm reviewed_model_manifest.cppm workspace_read.cppm
  PUBLIC FILE_SET
         HEADERS
         BASE_DIRS
         "${CMAKE_CURRENT_SOURCE_DIR}"
         FILES
         agent_service.hpp
         chat_prerequisites.hpp
         console_command.hpp
         console_engine.hpp
         console_service.hpp
         interaction_service.hpp
         run_control_console_bridge.hpp
         run_service.hpp
         rpc_semantics.hpp
         tcp_listener.hpp
         workspace_service.hpp)

set_target_properties(centurion_daemon_service PROPERTIES CXX_MODULE_STD ON)

target_link_libraries(
  centurion_daemon_service
  PUBLIC centurion_protocol_generated
  PRIVATE centurion::crypto centurion::identity centurion::model centurion::options centurion::warnings
          centurion::store centurion::notify centurion::async simdjson uv_a)

add_library(centurion_daemon_app STATIC)
add_library(centurion::daemon_app ALIAS centurion_daemon_app)

target_sources(
  centurion_daemon_app
  PRIVATE app.cpp engine.cpp ingress.cpp
  PRIVATE FILE_SET daemon_private_modules TYPE CXX_MODULES FILES
          engine.cppm
          error.cppm
  PUBLIC FILE_SET CXX_MODULES FILES app.cppm)

set_target_properties(centurion_daemon_app PROPERTIES CXX_MODULE_STD ON)

target_compile_definitions(
  centurion_daemon_app
  PRIVATE CENTURION_MIGRATIONS="${PROJECT_SOURCE_DIR}/migrations")

# ingress.cpp is a plain (non-module) translation unit that bridges to the
# embedded Protobuf service; it must not consume the std module.
set_source_files_properties(ingress.cpp PROPERTIES CXX_MODULE_STD OFF)

target_link_libraries(
  centurion_daemon_app
  PUBLIC centurion::activity centurion::async centurion::protocol
         centurion::store centurion::workflow centurion::lua
  PRIVATE centurion::daemon_service centurion::argparse centurion::config centurion::crypto centurion::identity
          centurion::options centurion::http centurion::model centurion::warnings simdjson spdlog::spdlog)

add_executable(centuriond main.cpp)

# Opt this target into `import std;` (experimental gate set in the top-level
# CMakeLists.txt). Scoped here rather than globally so third-party libs aren't
# forced to consume the std module.
set_target_properties(centuriond PROPERTIES CXX_MODULE_STD ON)

target_link_libraries(
  centuriond
  PRIVATE centurion::daemon_app
          centurion::options
          centurion::warnings)

set_target_properties(centuriond PROPERTIES OUTPUT_NAME centuriond)

install(TARGETS centuriond RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
