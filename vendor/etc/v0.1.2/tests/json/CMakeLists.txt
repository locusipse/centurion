add_executable(etc_json_tests
  test_json.cpp
)

target_link_libraries(etc_json_tests
  PRIVATE
    Catch2::Catch2WithMain
    etc::json
)

target_compile_features(etc_json_tests PRIVATE cxx_std_23)
set_target_properties(etc_json_tests PROPERTIES CXX_MODULE_STD ON)

catch_discover_tests(etc_json_tests)
