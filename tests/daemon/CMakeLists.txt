add_executable(centurion_daemon_tests daemon_tests.cpp evidence_staging_tests.cpp)

set_target_properties(centurion_daemon_tests PROPERTIES CXX_MODULE_STD ON)

target_compile_definitions(
  centurion_daemon_tests
  PRIVATE CENTURION_MIGRATIONS="${PROJECT_SOURCE_DIR}/migrations"
          CENTURION_PYTHON_EXECUTABLE="${CENTURION_PYTHON_EXECUTABLE}"
          CENTURION_FAKE_CLIPROXYAPI="${PROJECT_SOURCE_DIR}/tests/fakes/cliproxyapi.py"
          CENTURION_DAEMON_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/fixtures"
          CENTURION_ENGINE_SOURCE="${PROJECT_SOURCE_DIR}/src/lib/runtime/engine.cpp"
          CENTURION_FIXTURE_VENDOR="$<TARGET_FILE:centurion_fixture_vendor>")

add_dependencies(centurion_daemon_tests centurion_fixture_vendor)

target_link_libraries(
  centurion_daemon_tests
  PRIVATE centurion::runtime centurion::daemon_service centurion::daemon_model centurion::notify
          centurion::store centurion::options centurion::warnings centurion::test_support
          centurion::test_migration_ladder
          SQLite::SQLite3 Catch2::Catch2WithMain centurion_catch2_compat)

catch_discover_tests(
  centurion_daemon_tests
  TEST_PREFIX "centurion.daemon."
  PROPERTIES LABELS "daemon;integration")

add_executable(centurion_model_qualification_tests model_qualification_tests.cpp)

set_target_properties(centurion_model_qualification_tests PROPERTIES CXX_MODULE_STD ON)

target_compile_definitions(
  centurion_model_qualification_tests
  PRIVATE CENTURION_MIGRATIONS="${PROJECT_SOURCE_DIR}/migrations"
          CENTURION_MODEL_FIXTURES="${PROJECT_SOURCE_DIR}/tests/fakes/fixtures")

target_link_libraries(
  centurion_model_qualification_tests
  PRIVATE centurion::daemon_service centurion::daemon_model centurion::store centurion::options centurion::warnings
          Catch2::Catch2WithMain centurion_catch2_compat)

catch_discover_tests(
  centurion_model_qualification_tests
  TEST_PREFIX "centurion.daemon.model."
  PROPERTIES LABELS "daemon;model;unit")

add_executable(centurion_model_refresh_tests model_refresh_tests.cpp)

set_target_properties(centurion_model_refresh_tests PROPERTIES CXX_MODULE_STD ON)

target_compile_definitions(
  centurion_model_refresh_tests
  PRIVATE CENTURION_MIGRATIONS="${PROJECT_SOURCE_DIR}/migrations")

target_link_libraries(
  centurion_model_refresh_tests
  PRIVATE centurion::daemon_service centurion::daemon_model centurion::store centurion::options centurion::warnings
          Catch2::Catch2WithMain centurion_catch2_compat)

catch_discover_tests(
  centurion_model_refresh_tests
  TEST_PREFIX "centurion.daemon.model.refresh."
  PROPERTIES LABELS "daemon;model;service;unit")

add_executable(centurion_model_tool_protocol_tests model_tool_protocol_tests.cpp)

set_target_properties(centurion_model_tool_protocol_tests PROPERTIES CXX_MODULE_STD ON)

target_link_libraries(
  centurion_model_tool_protocol_tests
  PRIVATE centurion::daemon_service centurion::daemon_model centurion::model centurion::store centurion::options centurion::warnings
          Catch2::Catch2WithMain centurion_catch2_compat)

catch_discover_tests(
  centurion_model_tool_protocol_tests
  TEST_PREFIX "centurion.daemon.model.tool-protocol."
  PROPERTIES LABELS "daemon;model;tool;unit")

add_executable(centurion_daemon_process_tests process_tests.cpp)

set_target_properties(centurion_daemon_process_tests PROPERTIES CXX_MODULE_STD ON)

target_compile_definitions(
  centurion_daemon_process_tests
  PRIVATE CENTURION_DAEMON_BINARY="$<TARGET_FILE:centuriond>"
          CENTURION_CLI_BINARY="$<TARGET_FILE:centurion-cli>"
          CENTURION_MIGRATIONS="${PROJECT_SOURCE_DIR}/migrations")

target_link_libraries(
  centurion_daemon_process_tests
  PRIVATE centurion::daemon_healthcheck centurion::runtime_policy centurion::store centurion::options centurion::warnings
          centurion::host centurion::test_support Catch2::Catch2WithMain centurion_catch2_compat)

add_dependencies(centurion_daemon_process_tests centuriond centurion-cli)

catch_discover_tests(
  centurion_daemon_process_tests
  TEST_PREFIX "centurion.daemon.process."
  PROPERTIES LABELS "daemon;cli;process;integration")

add_executable(centurion_run_service_tests run_service_tests.cpp)

target_compile_definitions(
  centurion_run_service_tests
  PRIVATE CENTURION_MIGRATIONS="${PROJECT_SOURCE_DIR}/migrations")

target_link_libraries(
  centurion_run_service_tests
  PRIVATE centurion::daemon_service centurion::daemon_model centurion::notify centurion::runtime_policy centurion::store
          centurion::options centurion::warnings SQLite::SQLite3 Catch2::Catch2WithMain
          centurion_catch2_compat)

catch_discover_tests(
  centurion_run_service_tests
  TEST_PREFIX "centurion.daemon.service."
  PROPERTIES LABELS "daemon;service;unit")

add_executable(centurion_bundle_admission_tests bundle_admission_tests.cpp)

target_compile_definitions(
  centurion_bundle_admission_tests
  PRIVATE CENTURION_MIGRATIONS="${PROJECT_SOURCE_DIR}/migrations")

target_link_libraries(
  centurion_bundle_admission_tests
  # centurion::host supplies the real `admission_gate` the drain cases drive; the
  # gate is what serializes admission against draining (ADR-0050), and a stand-in
  # probe would prove nothing about where the refusal sits or how long its lease
  # is held.
  PRIVATE centurion::daemon_service centurion::daemon_model centurion::host centurion::notify centurion::runtime_policy
          centurion::store centurion::options centurion::warnings SQLite::SQLite3 Catch2::Catch2WithMain
          centurion_catch2_compat)

catch_discover_tests(
  centurion_bundle_admission_tests
  TEST_PREFIX "centurion.daemon.bundle."
  PROPERTIES LABELS "daemon;bundle;service;retirement;unit")

add_executable(centurion_bounded_stream_tests bounded_stream_tests.cpp)

set_target_properties(centurion_bounded_stream_tests PROPERTIES CXX_MODULE_STD ON)

target_link_libraries(
  centurion_bounded_stream_tests
  PRIVATE centurion::daemon_service centurion::options centurion::warnings
          Catch2::Catch2WithMain centurion_catch2_compat)

catch_discover_tests(
  centurion_bounded_stream_tests
  TEST_PREFIX "centurion.daemon.stream."
  PROPERTIES LABELS "daemon;stream;concurrency;unit")

add_executable(centurion_interaction_service_tests interaction_service_tests.cpp)

target_compile_definitions(
  centurion_interaction_service_tests
  PRIVATE CENTURION_MIGRATIONS="${PROJECT_SOURCE_DIR}/migrations")

target_link_libraries(
  centurion_interaction_service_tests
  PRIVATE centurion::daemon_service centurion::daemon_model centurion::runtime_policy centurion::store centurion::options centurion::warnings
          SQLite::SQLite3 Catch2::Catch2WithMain centurion_catch2_compat)

catch_discover_tests(
  centurion_interaction_service_tests
  TEST_PREFIX "centurion.daemon.interaction."
  PROPERTIES LABELS "daemon;interaction;service;unit")

add_executable(centurion_workspace_service_tests workspace_service_tests.cpp)

target_compile_definitions(
  centurion_workspace_service_tests
  PRIVATE CENTURION_MIGRATIONS="${PROJECT_SOURCE_DIR}/migrations")

target_link_libraries(
  centurion_workspace_service_tests
  PRIVATE centurion::daemon_service centurion::daemon_model centurion::store centurion::options centurion::warnings
          SQLite::SQLite3 Catch2::Catch2WithMain centurion_catch2_compat)

catch_discover_tests(
  centurion_workspace_service_tests
  TEST_PREFIX "centurion.daemon.workspace."
  PROPERTIES LABELS "daemon;workspace;service;unit")

add_executable(centurion_artifact_service_tests artifact_service_tests.cpp)

target_compile_definitions(
  centurion_artifact_service_tests
  PRIVATE CENTURION_MIGRATIONS="${PROJECT_SOURCE_DIR}/migrations")

target_link_libraries(
  centurion_artifact_service_tests
  PRIVATE centurion::daemon_service centurion::daemon_model centurion::runtime_policy centurion::store centurion::crypto centurion::options
          centurion::warnings SQLite::SQLite3 Catch2::Catch2WithMain centurion_catch2_compat)

catch_discover_tests(
  centurion_artifact_service_tests
  TEST_PREFIX "centurion.daemon.artifact."
  PROPERTIES LABELS "daemon;artifact;service;unit")

add_executable(centurion_rpc_audit_tests rpc_audit_tests.cpp)

set_target_properties(centurion_rpc_audit_tests PROPERTIES CXX_MODULE_STD ON)

target_compile_definitions(
  centurion_rpc_audit_tests
  PRIVATE CENTURION_MIGRATIONS="${PROJECT_SOURCE_DIR}/migrations")

target_link_libraries(
  centurion_rpc_audit_tests
  PRIVATE centurion::daemon_service centurion::daemon_model centurion::store centurion::crypto centurion::options
          centurion::warnings SQLite::SQLite3 Catch2::Catch2WithMain centurion_catch2_compat)

catch_discover_tests(
  centurion_rpc_audit_tests
  TEST_PREFIX "centurion.daemon.audit."
  PROPERTIES LABELS "daemon;audit;service;unit")

add_executable(centurion_artifact_readiness_tests artifact_readiness_tests.cpp)

set_target_properties(centurion_artifact_readiness_tests PROPERTIES CXX_MODULE_STD ON)

target_link_libraries(
  centurion_artifact_readiness_tests
  PRIVATE centurion::daemon_service centurion::daemon_model centurion::store centurion::options
          centurion::warnings Catch2::Catch2WithMain centurion_catch2_compat)

catch_discover_tests(
  centurion_artifact_readiness_tests
  TEST_PREFIX "centurion.daemon.artifact.readiness."
  PROPERTIES LABELS "daemon;artifact;readiness;service;unit")

add_executable(centurion_workspace_readiness_tests workspace_readiness_tests.cpp)

set_target_properties(centurion_workspace_readiness_tests PROPERTIES CXX_MODULE_STD ON)

target_link_libraries(
  centurion_workspace_readiness_tests
  PRIVATE centurion::daemon_service centurion::daemon_model centurion::store centurion::options
          centurion::warnings Catch2::Catch2WithMain centurion_catch2_compat)

target_compile_definitions(centurion_workspace_readiness_tests PRIVATE CENTURION_MIGRATIONS="${PROJECT_SOURCE_DIR}/migrations")

catch_discover_tests(
  centurion_workspace_readiness_tests
  TEST_PREFIX "centurion.daemon.workspace.readiness."
  PROPERTIES LABELS "daemon;workspace;readiness;capability;service;unit")

add_executable(centurion_workspace_read_tests workspace_read_tests.cpp)

set_target_properties(centurion_workspace_read_tests PROPERTIES CXX_MODULE_STD ON)

target_link_libraries(
  centurion_workspace_read_tests
  PRIVATE centurion::daemon_service centurion::daemon_model centurion::store centurion::options centurion::warnings
          Catch2::Catch2WithMain centurion_catch2_compat)

catch_discover_tests(
  centurion_workspace_read_tests
  TEST_PREFIX "centurion.daemon.workspace.read."
  PROPERTIES LABELS "daemon;workspace;tool;filesystem;unit")

add_executable(centurion_console_service_tests console_service_tests.cpp)

target_compile_definitions(
  centurion_console_service_tests
  PRIVATE CENTURION_MIGRATIONS="${PROJECT_SOURCE_DIR}/migrations")

target_link_libraries(
  centurion_console_service_tests
  PRIVATE centurion::daemon_service centurion::daemon_model centurion::runtime_policy centurion::store centurion::options centurion::warnings
          SQLite::SQLite3 Catch2::Catch2WithMain centurion_catch2_compat)

catch_discover_tests(
  centurion_console_service_tests
  TEST_PREFIX "centurion.daemon.console."
  PROPERTIES LABELS "daemon;console;service;unit")

add_executable(centurion_console_command_tests console_command_tests.cpp)

target_link_libraries(
  centurion_console_command_tests
  PRIVATE centurion::daemon_service centurion::daemon_model centurion::options centurion::warnings Catch2::Catch2WithMain
          centurion_catch2_compat)

catch_discover_tests(
  centurion_console_command_tests
  TEST_PREFIX "centurion.daemon.console.command."
  PROPERTIES LABELS "daemon;console;command;unit")

add_executable(centurion_tcp_listener_tests tcp_listener_tests.cpp)

target_compile_definitions(
  centurion_tcp_listener_tests
  PRIVATE CENTURION_MIGRATIONS="${PROJECT_SOURCE_DIR}/migrations")

target_link_libraries(
  centurion_tcp_listener_tests
  PRIVATE centurion::daemon_service centurion::daemon_model centurion::notify centurion::runtime_policy centurion::store
          centurion::crypto centurion::options centurion::warnings SQLite::SQLite3 Catch2::Catch2WithMain
          centurion_catch2_compat)

catch_discover_tests(
  centurion_tcp_listener_tests
  TEST_PREFIX "centurion.daemon.service.tcp."
  PROPERTIES LABELS "daemon;service;tcp;listener;integration")

add_executable(centurion_workspace_tool_config_tests workspace_tool_config_tests.cpp)

set_target_properties(centurion_workspace_tool_config_tests PROPERTIES CXX_MODULE_STD ON)

target_link_libraries(
  centurion_workspace_tool_config_tests
  PRIVATE centurion::daemon_workspace_tool_config centurion::store etc::config centurion::options
          centurion::warnings Catch2::Catch2WithMain centurion_catch2_compat)

catch_discover_tests(
  centurion_workspace_tool_config_tests
  TEST_PREFIX "centurion.daemon.config.workspace-tools."
  PROPERTIES LABELS "daemon;config;workspace;unit")

# The configured bundle directory (ADR-0055): manifest validation and the
# startup install/publish path, exercised against a migrated database without
# running a daemon.
add_executable(centurion_bundle_loading_tests bundle_loading_tests.cpp)

set_target_properties(centurion_bundle_loading_tests PROPERTIES CXX_MODULE_STD ON)

target_compile_definitions(
  centurion_bundle_loading_tests
  PRIVATE CENTURION_MIGRATIONS="${PROJECT_SOURCE_DIR}/migrations")

target_link_libraries(
  centurion_bundle_loading_tests
  PRIVATE centurion::daemon_bundles centurion::crypto centurion::store centurion::options centurion::warnings
          Catch2::Catch2WithMain centurion_catch2_compat)

catch_discover_tests(
  centurion_bundle_loading_tests
  TEST_PREFIX "centurion.daemon.bundles."
  PROPERTIES LABELS "daemon")

add_executable(centurion_provider_host_tests provider_host_tests.cpp)

add_dependencies(centurion_provider_host_tests centurion_fixture_vendor)

target_compile_definitions(
  centurion_provider_host_tests
  PRIVATE CENTURION_MIGRATIONS="${PROJECT_SOURCE_DIR}/migrations"
          CENTURION_FIXTURE_VENDOR="$<TARGET_FILE:centurion_fixture_vendor>")

target_link_libraries(
  centurion_provider_host_tests
  PRIVATE centurion::provider centurion::command_exec centurion::workspace_activity centurion::daemon_service centurion::daemon_model centurion::host centurion::notify
          centurion::runtime_policy centurion::crypto centurion::store centurion::options centurion::warnings SQLite::SQLite3
          Catch2::Catch2WithMain centurion_catch2_compat)

catch_discover_tests(
  centurion_provider_host_tests
  TEST_PREFIX "centurion.provider.host."
  PROPERTIES LABELS "provider;daemon;unit")
