# `centuriond`'s composition: the engine's daemon over Centurion's activities, with Centurion's store migrated
# before the daemon lock and `interaction.answer` and `run.signal` withheld from socket callers. The
# `centuriond` binary and the `centurion` binary's `serve` alias both serve through it.
centurion_add_module(daemon
  LAYER domain
  DOMAIN daemon
  INTERFACES daemon.cppm
  SOURCES daemon.cpp actors.cpp actions.cpp review.cpp telemetry.cpp workspace.cpp
  DEPS
    etcli::etcli
    etcli::run
    centurion_engine::async
    centurion_engine::commands
    centurion_engine::extension
    centurion_engine::runtime
    centurion_engine::store
    centurion_engine::transport
    centurion_engine::wire
    centurion::store
  PRIVATE_DEPS
    centurion::capabilities
    centurion::capability
    centurion::config
    centurion::host
    centurion::process
    centurion_engine::capability
    centurion_engine::client
    centurion_engine::crypto
    centurion_engine::json
    centurion_engine::log
    centurion_engine::telemetry
  TEST_DEPS
    centurion::capabilities
    centurion::host
    centurion_engine::log
    centurion_engine::telemetry
    centurion::store
    centurion_engine::async
    centurion_engine::capability
    centurion_engine::extension
    centurion_engine::json
    centurion_engine::runtime
    centurion_engine::client
    centurion_engine::store_sqlite
    centurion_engine::wire)

target_compile_definitions(centurion_daemon PRIVATE CENTURION_VERSION="${PROJECT_VERSION}")
if(TARGET centurion_daemon_tests)
  target_compile_definitions(centurion_daemon_tests PRIVATE CENTURION_VERSION="${PROJECT_VERSION}"
                             CENTURION_DAEMON_TEST_BUNDLES="${CMAKE_CURRENT_SOURCE_DIR}/testdata/bundles"
                             CENTURION_FAKE_CLAUDE="${PROJECT_SOURCE_DIR}/src/host/testdata/fake-claude"
                             CENTURION_CALL_ANCHOR="$<TARGET_FILE:centurion_call_anchor>")
  # The calls the tests run start their vendor program through the built anchor; the build order is not a link edge.
  add_dependencies(centurion_daemon_tests centurion_call_anchor)
  if(CENTURION_IMPULSOR_SESSION)
    target_compile_definitions(centurion_daemon_tests PRIVATE CENTURION_IMPULSOR_SESSION)
  endif()
endif()
