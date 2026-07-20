add_executable(etc_config_tests
  test_schema.cpp
  test_loader.cpp
)

target_link_libraries(etc_config_tests
  PRIVATE
    Catch2::Catch2WithMain
    etc::config
)

target_compile_features(etc_config_tests PRIVATE cxx_std_23)
set_target_properties(etc_config_tests PROPERTIES CXX_MODULE_STD ON)

catch_discover_tests(etc_config_tests)
