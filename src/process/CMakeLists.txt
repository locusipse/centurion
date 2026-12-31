# Centurion's process capabilities: `process.exec` and `clock` as implementations of the engine's capability interface,
# the grant checks that go with them, and the `centurion.check@1` and `centurion.commit@1` activities over them.
# `centurion.process.install` is the one call that registers them on a runtime's options.

# The check activity's Lua source (from the flat lua/ folder) is embedded in a generated source.
set(_centurion_check_lua "${PROJECT_SOURCE_DIR}/lua/check.lua")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_centurion_check_lua}")
file(READ "${_centurion_check_lua}" CENTURION_CHECK_LUA)
configure_file(check_lua.cpp.in "${CMAKE_CURRENT_BINARY_DIR}/check_lua.cpp" @ONLY)
# So is the commit activity's.
set(_centurion_commit_lua "${PROJECT_SOURCE_DIR}/lua/commit.lua")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_centurion_commit_lua}")
file(READ "${_centurion_commit_lua}" CENTURION_COMMIT_LUA)
configure_file(commit_lua.cpp.in "${CMAKE_CURRENT_BINARY_DIR}/commit_lua.cpp" @ONLY)

centurion_add_module(process
  LAYER domain
  DOMAIN process
  INTERFACES grants.cppm exec.cppm clock.cppm install.cppm
  SOURCES grants.cpp exec.cpp clock.cpp install.cpp "${CMAKE_CURRENT_BINARY_DIR}/check_lua.cpp"
          "${CMAKE_CURRENT_BINARY_DIR}/commit_lua.cpp"
  DEPS
    centurion::capability
    centurion::pool_lease
    centurion::script_entry
    centurion::supervisor
    centurion_engine::async
    centurion_engine::capability
    centurion_engine::extension
    centurion_engine::json
    centurion_engine::runtime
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
