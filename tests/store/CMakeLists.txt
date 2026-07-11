add_executable(centurion_store_tests store_tests.cpp)

set_target_properties(centurion_store_tests PROPERTIES CXX_MODULE_STD ON)

# Catch2 uses __COUNTER__ to generate unique test-registration symbols. Clang
# diagnoses that extension under this project's C++23 warning policy. Keep the
# compatibility exception downstream of centurion::warnings so it is applied
# after -Wpedantic.
add_library(centurion_catch2_compat INTERFACE)
target_compile_options(
  centurion_catch2_compat
  INTERFACE
    $<$<OR:$<CXX_COMPILER_ID:Clang>,$<CXX_COMPILER_ID:AppleClang>>:-Wno-c2y-extensions>)

target_compile_definitions(
  centurion_store_tests
  PRIVATE CENTURION_STORE_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/fixtures")

target_link_libraries(
  centurion_store_tests
  PRIVATE centurion::store centurion::options centurion::warnings
          Catch2::Catch2 centurion_catch2_compat)

list(APPEND CMAKE_MODULE_PATH "${Catch2_SOURCE_DIR}/extras")
include(Catch)

catch_discover_tests(
  centurion_store_tests
  TEST_PREFIX "centurion.store."
  PROPERTIES LABELS "store;unit")
