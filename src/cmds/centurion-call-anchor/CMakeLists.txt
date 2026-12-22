# The `centurion-call-anchor` binary: the program Centurion starts an agent call's vendor program through, so that every process
# the call starts, in whatever session, is attributed to it and can be ended with the call. It answers `--version` and `--help`
# like every program Centurion installs, and does nothing else when started by hand.
centurion_add_executable(centurion_call_anchor
  LAYER cmd
  ENTRY main.cpp
  OUTPUT_NAME centurion-call-anchor
  DEPS
    centurion::process_identity
    etcli::etcli
    etcli::run
  TEST_DEPS
    centurion::capabilities
    centurion_engine::crypto)

foreach(target centurion_call_anchor centurion_call_anchor_tests)
  if(TARGET ${target})
    target_compile_definitions(${target} PRIVATE CENTURION_VERSION="${PROJECT_VERSION}")
  endif()
endforeach()

if(TARGET centurion_call_anchor_tests)
  # The tests run the binary; the build order is not a link edge.
  add_dependencies(centurion_call_anchor_tests centurion_call_anchor)
  target_compile_definitions(centurion_call_anchor_tests PRIVATE CENTURION_CALL_ANCHOR="$<TARGET_FILE:centurion_call_anchor>")
endif()
