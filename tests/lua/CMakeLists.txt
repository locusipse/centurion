add_executable(centurion_lua_tests lua_tests.cpp)

set_target_properties(centurion_lua_tests PROPERTIES CXX_MODULE_STD ON)

target_link_libraries(
  centurion_lua_tests
  PRIVATE centurion::lua centurion::runtime_policy centurion::options centurion::warnings
          Catch2::Catch2WithMain centurion_catch2_compat)

catch_discover_tests(centurion_lua_tests TEST_PREFIX "centurion.lua."
                     PROPERTIES LABELS "lua")
