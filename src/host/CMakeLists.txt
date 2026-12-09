# The session integration test uses the real Impulsor library without extending the production registry.
if(CENTURION_IMPULSOR_SESSION)
  set(_centurion_host_session_test_deps
    centurion_engine::capability centurion_engine::workflow centurion_engine::transport impulsor::session_library)
  set(_centurion_host_session_interfaces colours_live.cppm session_codex_rollout.cppm session_claude_hooks.cppm session_docker.cppm session_guest.cppm session_process.cppm)
  set(_centurion_host_session_sources colours_live.cpp session_codex_rollout.cpp session_claude_hooks.cpp session_docker.cpp session_guest.cpp session_process.cpp)
  set(_centurion_host_session_deps impulsor::session_library)
endif()

# Centurion's composition of the engine: the extension registry that serves its activities, and the runtime
# options a Centurion process opens the engine with (ADR-0058).
centurion_add_module(host
  LAYER domain
  DOMAIN host
  INTERFACES retained_artifact.cppm agent_contract.cppm agent_run.cppm agent_capability.cppm host.cppm colours_fixture.cppm colours_session.cppm live_terminal.cppm live_terminal_discovery.cppm live_terminal_feed.cppm live_terminal_socket.cppm session_claude_observer.cppm session_codex_observer.cppm session_profile.cppm session_replay.cppm session_run.cppm session_stdout.cppm session_turn.cppm
    ${_centurion_host_session_interfaces}
  SOURCES retained_artifact.cpp agent_contract.cpp agent_run.cpp agent_capability.cpp host.cpp colours_fixture.cpp colours_session.cpp live_terminal.cpp live_terminal_discovery.cpp live_terminal_feed.cpp live_terminal_socket.cpp session_claude_observer.cpp session_codex_observer.cpp session_profile.cpp session_replay.cpp session_run.cpp session_stdout.cpp session_turn.cpp
    ${_centurion_host_session_sources}
  DEPS
    centurion_engine::async
    centurion_engine::capability
    centurion_engine::crypto
    centurion_engine::extension
    centurion_engine::json
    centurion_engine::runtime
    centurion_engine::store
  PRIVATE_DEPS
    centurion_engine::activity
    centurion_engine::scheduler
    centurion_engine::transport
    centurion_engine::workflow
    ${_centurion_host_session_deps}
  TEST_DEPS
    centurion_engine::activity
    centurion_engine::client
    centurion_engine::crypto
    centurion_engine::json
    centurion_engine::scheduler
    centurion_engine::store_sqlite
    ${_centurion_host_session_test_deps})

# agent_run builds its real runner only with the session library and is a stub otherwise.
if(CENTURION_IMPULSOR_SESSION)
  target_compile_definitions(centurion_host PRIVATE CENTURION_IMPULSOR_SESSION)
endif()

# The tests run bundles from the source tree.
if(TARGET centurion_host_tests)
  target_compile_definitions(centurion_host_tests PRIVATE
    CENTURION_OUTPUT_PUBLISHER="${PROJECT_SOURCE_DIR}/scripts/publish-attempt-output.py"
    CENTURION_FAKE_CLAUDE="${CMAKE_CURRENT_SOURCE_DIR}/testdata/fake-claude"
    CENTURION_HOST_TEST_BUNDLES="${CMAKE_CURRENT_SOURCE_DIR}/testdata/bundles")
  if(CENTURION_IMPULSOR_SESSION)
    target_compile_definitions(centurion_host_tests PRIVATE CENTURION_IMPULSOR_SESSION)
  endif()
endif()
