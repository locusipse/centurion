add_executable(etc_log_tests
  test_log.cpp
)

target_link_libraries(etc_log_tests
  PRIVATE
    Catch2::Catch2WithMain
    etc::log
)

target_compile_features(etc_log_tests PRIVATE cxx_std_23)
set_target_properties(etc_log_tests PROPERTIES CXX_MODULE_STD ON)

catch_discover_tests(etc_log_tests)
