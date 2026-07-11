add_executable(centurion_model_tests model_tests.cpp openai_chat_tests.cpp)

set_target_properties(centurion_model_tests PROPERTIES CXX_MODULE_STD ON)

target_link_libraries(
  centurion_model_tests
  PRIVATE centurion::model centurion::http centurion::options
          centurion::warnings Catch2::Catch2WithMain centurion_catch2_compat)

catch_discover_tests(
  centurion_model_tests
  TEST_PREFIX "centurion.model."
  PROPERTIES LABELS "model")
