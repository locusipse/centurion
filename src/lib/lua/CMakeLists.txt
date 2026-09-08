# ------------------------------------------------------------------------------
# centurion::lua — sandboxed Lua workflow evaluator adapter.
# ------------------------------------------------------------------------------
add_library(centurion_lua STATIC)
add_library(centurion::lua ALIAS centurion_lua)

target_sources(
  centurion_lua
  PRIVATE lua.cpp
  PUBLIC FILE_SET CXX_MODULES FILES lua.cppm)

set_target_properties(centurion_lua PROPERTIES CXX_MODULE_STD ON)

target_link_libraries(
  centurion_lua
  PUBLIC centurion::async centurion::extension centurion::workflow
  PRIVATE centurion::crypto centurion::options centurion::warnings Lua::Lua etc::json)
