# The session integration tests use the real Impulsor library without extending the production registry.
if(CENTURION_IMPULSOR_SESSION)
  set(_centurion_capabilities_session_test_deps
    centurion_engine::capability centurion_engine::workflow centurion_engine::transport impulsor::session_library)
  set(_centurion_capabilities_session_interfaces session_codex_rollout.cppm session_claude_hooks.cppm session_docker.cppm session_guest.cppm session_process.cppm)
  set(_centurion_capabilities_session_sources session_codex_rollout.cpp session_claude_hooks.cpp session_docker.cpp session_guest.cpp session_process.cpp)
  set(_centurion_capabilities_session_deps impulsor::session_library)
endif()

# The capabilities Centurion serves to a workflow and what they stand on: `store.put`, `store.read`, `store.document`,
# `agent.run`, `turn.call`, `workspace.changes`, `workspace.read` and the `session.run` pieces, with their contracts, the
# processes and sandboxes they start, the model providers, and the telemetry wrapper. Nothing here imports the
# composition in `centurion.host`, which registers them.
centurion_add_module(capabilities
  LAYER domain
  DOMAIN capabilities
  INTERFACES retained_artifact.cppm call_processes.cppm git_sandbox.cppm state_store.cppm agent_contract.cppm codex_cost.cppm agent_run.cppm agent_capability.cppm workspace_changes.cppm workspace_capability.cppm workspace_take.cppm workspace_read.cppm https.cppm json_check.cppm anthropic_turn.cppm turn_contract.cppm model_call_record.cppm turn_capability.cppm git_publish.cppm store_capability.cppm store_read_capability.cppm spec_annotations.cppm spec_capability.cppm telemetry.cppm colours_fixture.cppm live_terminal.cppm live_terminal_discovery.cppm live_terminal_feed.cppm live_terminal_socket.cppm session_claude_observer.cppm session_codex_observer.cppm session_profile.cppm session_replay.cppm session_stdout.cppm session_turn.cppm
    ${_centurion_capabilities_session_interfaces}
  SOURCES retained_artifact.cpp call_processes.cpp git_sandbox.cpp state_store.cpp agent_contract.cpp codex_cost.cpp agent_run.cpp agent_capability.cpp workspace_changes.cpp workspace_capability.cpp workspace_take.cpp workspace_read.cpp https.cpp json_check.cpp anthropic_turn.cpp turn_contract.cpp model_call_record.cpp turn_capability.cpp git_publish.cpp store_capability.cpp store_read_capability.cpp spec_annotations.cpp spec_capability.cpp telemetry.cpp colours_fixture.cpp live_terminal.cpp live_terminal_discovery.cpp live_terminal_feed.cpp live_terminal_socket.cpp session_claude_observer.cpp session_codex_observer.cpp session_profile.cpp session_replay.cpp session_stdout.cpp session_turn.cpp
    ${_centurion_capabilities_session_sources}
  DEPS
    centurion::capability
    centurion::pool_lease
    centurion::process_identity
    centurion_engine::async
    centurion_engine::capability
    centurion_engine::crypto
    centurion_engine::json
    centurion_engine::runtime
    centurion_engine::log
    centurion_engine::store
    centurion_engine::telemetry
    centurion::store
  PRIVATE_DEPS
    centurion_system::libcurl
    centurion::supervisor
    ${_centurion_capabilities_session_deps}
  TEST_DEPS
    centurion::host
    centurion_engine::activity
    centurion_engine::client
    centurion_engine::crypto
    centurion_engine::extension
    centurion_engine::json
    centurion_engine::scheduler
    centurion_engine::store_sqlite
    ${_centurion_capabilities_session_test_deps})

# agent_run builds its real runner only with the session library and is a stub otherwise.
if(CENTURION_IMPULSOR_SESSION)
  target_compile_definitions(centurion_capabilities PRIVATE CENTURION_IMPULSOR_SESSION)
endif()

# The tests run the fakes and bundles in the host's testdata folder, which every target's tests share.
if(TARGET centurion_capabilities_tests)
  target_compile_definitions(centurion_capabilities_tests PRIVATE
    CENTURION_OUTPUT_PUBLISHER="${PROJECT_SOURCE_DIR}/scripts/publish-attempt-output.py"
    CENTURION_FAKE_CLAUDE="${PROJECT_SOURCE_DIR}/src/host/testdata/fake-claude"
    CENTURION_FAKE_CODEX="${PROJECT_SOURCE_DIR}/src/host/testdata/fake-codex"
    CENTURION_FAKE_GIT="${PROJECT_SOURCE_DIR}/src/host/testdata/fake-git"
    CENTURION_FAKE_GH="${PROJECT_SOURCE_DIR}/src/host/testdata/fake-gh"
    CENTURION_STRICT_SCHEMA_VECTORS="${PROJECT_SOURCE_DIR}/src/host/testdata/strict-schema-vectors.json"
    CENTURION_LINK_SWAPPER="${PROJECT_SOURCE_DIR}/src/host/testdata/link-swapper.py"
    CENTURION_HOST_TEST_BUNDLES="${PROJECT_SOURCE_DIR}/src/host/testdata/bundles"
    CENTURION_TLS_SERVER="${PROJECT_SOURCE_DIR}/src/host/testdata/tls-server.py"
    CENTURION_CALL_ANCHOR="$<TARGET_FILE:centurion_call_anchor>")
  # The calls the tests run start their vendor program through the built anchor; the build order is not a link edge.
  add_dependencies(centurion_capabilities_tests centurion_call_anchor)
  if(CENTURION_IMPULSOR_SESSION)
    target_compile_definitions(centurion_capabilities_tests PRIVATE CENTURION_IMPULSOR_SESSION)
  endif()
endif()
