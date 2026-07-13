add_executable(centurion_service_tests run_service_tests.cpp)

target_compile_definitions(
  centurion_service_tests
  PRIVATE CENTURION_MIGRATIONS="${PROJECT_SOURCE_DIR}/migrations")

target_link_libraries(
  centurion_service_tests
  PRIVATE centurion::service centurion::notify centurion::store centurion::options
          centurion::warnings Catch2::Catch2WithMain centurion_catch2_compat)

catch_discover_tests(
  centurion_service_tests
  TEST_PREFIX "centurion.service."
  PROPERTIES LABELS "service;unit")

# ------------------------------------------------------------------------------
# Loopback TCP transport slice (ADR-0003, tech-spec 468). Real-socket,
# in-process coverage of the framing, service parity, live follow, frame
# rejection, and structured teardown. Labelled so the asan networking gate
# ('tcp|listener|daemon|service') selects it.
# ------------------------------------------------------------------------------
add_executable(centurion_tcp_listener_tests tcp_listener_tests.cpp)

target_compile_definitions(
  centurion_tcp_listener_tests
  PRIVATE CENTURION_MIGRATIONS="${PROJECT_SOURCE_DIR}/migrations")

target_link_libraries(
  centurion_tcp_listener_tests
  PRIVATE centurion::service centurion::notify centurion::store centurion::options
          centurion::warnings Catch2::Catch2WithMain centurion_catch2_compat)

catch_discover_tests(
  centurion_tcp_listener_tests
  TEST_PREFIX "centurion.service.tcp."
  PROPERTIES LABELS "service;tcp;listener;integration")
