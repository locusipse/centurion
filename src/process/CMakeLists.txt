# Centurion's process capabilities: `process.exec` and `clock` as implementations of the engine's capability interface,
# and the grant checks that go with them (ADR-0060, ADR-0087). Nothing here registers them; the host does.
centurion_add_module(process
  LAYER domain
  DOMAIN process
  INTERFACES grants.cppm exec.cppm clock.cppm
  SOURCES grants.cpp exec.cpp clock.cpp
  DEPS
    centurion::supervisor
    centurion_engine::async
    centurion_engine::capability
    centurion_engine::json
    centurion_engine::store
  PRIVATE_DEPS
    centurion_engine::crypto
  TEST_DEPS
    centurion_engine::async)

# The tests run the supervisor's fixture tool; the build order is not a link edge.
if(TARGET centurion_process_tests)
  add_dependencies(centurion_process_tests centurion_supervisor_fixture)
  target_compile_definitions(centurion_process_tests PRIVATE
    CENTURION_SUPERVISOR_FIXTURE="$<TARGET_FILE:centurion_supervisor_fixture>")
endif()
