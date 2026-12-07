# The session integration test uses the real Impulsor library without extending the production registry.
if(CENTURION_IMPULSOR_SESSION)
  set(_centurion_host_session_test_deps
    centurion_engine::capability centurion_engine::workflow impulsor::session_library)
endif()

# Centurion's composition of the engine: the extension registry that serves its activities, and the runtime
# options a Centurion process opens the engine with (ADR-0058).
centurion_add_module(host
  LAYER domain
  DOMAIN host
  INTERFACES host.cppm
  SOURCES host.cpp
  DEPS
    centurion_engine::async
    centurion_engine::extension
    centurion_engine::runtime
  TEST_DEPS
    centurion_engine::activity
    centurion_engine::crypto
    centurion_engine::json
    centurion_engine::scheduler
    centurion_engine::store
    ${_centurion_host_session_test_deps})

# The tests run bundles from the source tree.
if(TARGET centurion_host_tests)
  target_compile_definitions(centurion_host_tests PRIVATE
    CENTURION_HOST_TEST_BUNDLES="${CMAKE_CURRENT_SOURCE_DIR}/testdata/bundles")
  if(CENTURION_IMPULSOR_SESSION)
    target_compile_definitions(centurion_host_tests PRIVATE CENTURION_IMPULSOR_SESSION)
  endif()
endif()
