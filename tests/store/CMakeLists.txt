add_executable(centurion_store_tests store_tests.cpp)

set_target_properties(centurion_store_tests PROPERTIES CXX_MODULE_STD ON)

target_compile_definitions(
  centurion_store_tests
  PRIVATE CENTURION_STORE_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/fixtures")

target_link_libraries(
  centurion_store_tests
  PRIVATE centurion::store centurion::options centurion::warnings)

add_test(NAME centurion.store COMMAND centurion_store_tests)
