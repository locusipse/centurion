# The `centurion` binary: the engine's command families over Centurion's activities.
centurion_add_executable(centurion
  LAYER cmd
  ENTRY main.cpp
  OUTPUT_NAME centurion
  INTERFACES application.cppm tree.cppm
  SOURCES actor.cpp annotate.cpp application.cpp colours_inspect.cpp colours_preflight.cpp daemon_connection.cpp database_copy.cpp delivery_show.cpp delivery_start.cpp eval.cpp gates.cpp grants.cpp plan.cpp pool.cpp recording_export.cpp rehearse.cpp run_metrics.cpp store_access.cpp terminal.cpp turn_progress.cpp watch.cpp workflows.cpp workspace.cpp workflow_check.cpp
  DEPS
    centurion::capabilities
    centurion::config
    centurion::daemon
    centurion::host
    centurion::pool_lease
    centurion::process
    centurion::store
    centurion_engine::async
    etcli::etcli
    etcli::run
    centurion_engine::client
    centurion_engine::crypto
    centurion_engine::json
    centurion_engine::lua
    centurion_engine::transport
    centurion_engine::commands
    centurion_engine::runtime
    centurion_engine::scheduler
    centurion_engine::store
    centurion_engine::telemetry
    centurion_engine::version
    centurion_engine::workflow
    centurion_engine::wire
  TEST_DEPS
    centurion_engine::activity
    centurion_engine::capability
    centurion_engine::extension
    centurion_engine::store
    centurion_engine::store_sqlite)

foreach(target centurion centurion_tests)
  if(TARGET ${target})
    target_compile_options(${target} PRIVATE -fconstexpr-steps=1073741824)
    target_compile_definitions(${target} PRIVATE CENTURION_VERSION="${PROJECT_VERSION}")
    if(CENTURION_IMPULSOR_SESSION)
      target_compile_definitions(${target} PRIVATE CENTURION_IMPULSOR_SESSION)
    endif()
  endif()
endforeach()
if(TARGET centurion_tests)
  target_compile_definitions(centurion_tests PRIVATE
    CENTURION_TEST_BUNDLES="${PROJECT_SOURCE_DIR}/src/host/testdata/bundles"
    CENTURION_CHECK_EXAMPLE="${PROJECT_SOURCE_DIR}/plugins/centurion/skills/author-workflow/examples/check"
    CENTURION_FAKE_CLAUDE="${PROJECT_SOURCE_DIR}/src/host/testdata/fake-claude"
    CENTURION_FAKE_CODEX="${PROJECT_SOURCE_DIR}/src/host/testdata/fake-codex"
    CENTURION_FAKE_GIT="${PROJECT_SOURCE_DIR}/src/host/testdata/fake-git"
    CENTURION_FAKE_GH="${PROJECT_SOURCE_DIR}/src/host/testdata/fake-gh"
    CENTURION_EXAMPLES="${PROJECT_SOURCE_DIR}/plugins/centurion/skills/author-workflow/examples"
    CENTURION_LUA="${PROJECT_SOURCE_DIR}/lua"
    CENTURION_AGENT_CALL="${PROJECT_SOURCE_DIR}/plugins/centurion/skills/author-workflow/library/agent-call"
    CENTURION_WORKFLOW_LIBRARY="${PROJECT_SOURCE_DIR}/src/host/testdata/bundles/workflow-library"
    CENTURION_WORKFLOW_VENDORS="${PROJECT_SOURCE_DIR}/src/host/testdata/bundles/workflow-vendors"
    CENTURION_WORKFLOW_GATE="${PROJECT_SOURCE_DIR}/src/host/testdata/bundles/workflow-gate"
    CENTURION_WORKFLOW_GATE_CHILD="${PROJECT_SOURCE_DIR}/src/host/testdata/bundles/workflow-gate-child"
    CENTURION_WORKFLOW_CHANGES="${PROJECT_SOURCE_DIR}/src/host/testdata/bundles/workflow-changes"
    CENTURION_WORKFLOW_SPEC="${PROJECT_SOURCE_DIR}/src/host/testdata/bundles/workflow-spec"
    CENTURION_HOME_030="${PROJECT_SOURCE_DIR}/src/host/testdata/home-0.3.0"
    CENTURION_HOME_040="${PROJECT_SOURCE_DIR}/src/host/testdata/home-0.4.0"
    CENTURION_SURFACE="${CMAKE_CURRENT_SOURCE_DIR}/command-surface.txt"
    CENTURION_EVAL_REPORTS="${CMAKE_CURRENT_SOURCE_DIR}/testdata/eval-report")
  # The check tests run the supervisor's fixture tool, and the daemon-mode tests the `centuriond` that `--daemon auto`
  # starts and the `centurion` binary itself, as concurrent commands; the build order is not a link edge.
  add_dependencies(centurion_tests centurion_supervisor_fixture centuriond centurion)
  target_compile_definitions(centurion_tests PRIVATE CENTURIOND_BIN="$<TARGET_FILE:centuriond>")
  target_compile_definitions(centurion_tests PRIVATE CENTURION_BIN="$<TARGET_FILE:centurion>")
  target_compile_definitions(centurion_tests PRIVATE
    CENTURION_SUPERVISOR_FIXTURE="$<TARGET_FILE:centurion_supervisor_fixture>")
endif()
