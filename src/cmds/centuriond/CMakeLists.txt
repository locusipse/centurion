# The `centuriond` binary: the engine's daemon over Centurion's activities and operations, with the store migrated
# before the lock and the direct answer and signal withheld. Its composition is `centurion.daemon`.
centurion_add_executable(centuriond
  LAYER cmd
  ENTRY main.cpp
  OUTPUT_NAME centuriond
  DEPS
    centurion::capabilities
    centurion::daemon
    centurion::host
    centurion_engine::telemetry
  TEST_DEPS
    etcli::etcli
    centurion::host
    centurion::store
    centurion_engine::async
    centurion_engine::client
    centurion_engine::extension
    centurion_engine::transport
    centurion_engine::wire)

if(TARGET centuriond_tests)
  # The tests run the binary; the build order is not a link edge.
  add_dependencies(centuriond_tests centuriond)
  target_compile_definitions(centuriond_tests PRIVATE CENTURIOND_BIN="$<TARGET_FILE:centuriond>"
    CENTURIOND_SURFACE="${CMAKE_CURRENT_SOURCE_DIR}/command-surface.txt")
endif()
