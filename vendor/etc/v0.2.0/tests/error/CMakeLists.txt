add_executable(etc_error_tests
  test_error.cpp
)

target_link_libraries(etc_error_tests
  PRIVATE
    Catch2::Catch2WithMain
    etc::error
)

target_compile_features(etc_error_tests PRIVATE cxx_std_23)
set_target_properties(etc_error_tests PROPERTIES CXX_MODULE_STD ON)

catch_discover_tests(etc_error_tests)
