add_executable(centurion_http_tests http_tests.cpp sse_tests.cpp)

set_target_properties(centurion_http_tests PROPERTIES CXX_MODULE_STD ON)

target_compile_definitions(
  centurion_http_tests
  PRIVATE CENTURION_PYTHON_EXECUTABLE="${CENTURION_PYTHON_EXECUTABLE}"
          CENTURION_FAKE_CLIPROXYAPI="${PROJECT_SOURCE_DIR}/tests/fakes/cliproxyapi.py"
          CENTURION_HTTP_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/fixtures")

target_link_libraries(
  centurion_http_tests
  PRIVATE centurion::http centurion::async centurion::options
          centurion::warnings Catch2::Catch2WithMain centurion_catch2_compat)

catch_discover_tests(
  centurion_http_tests
  TEST_PREFIX "centurion.http."
  PROPERTIES LABELS "http;model;integration")
