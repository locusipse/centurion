# ------------------------------------------------------------------------------
# centurion::command_exec — the stock `command.exec` activity, which runs a
# command a consumer's policy allowlists. It sits above centurion::exec because
# it needs the activity and store vocabularies; the supervisor below it needs
# neither to run a process.
# ------------------------------------------------------------------------------
add_library(centurion_command_exec STATIC)
add_library(centurion::command_exec ALIAS centurion_command_exec)

target_sources(centurion_command_exec PUBLIC FILE_SET CXX_MODULES FILES command_exec.cppm)
target_sources(centurion_command_exec PRIVATE command_exec.cpp)

set_target_properties(centurion_command_exec PROPERTIES CXX_MODULE_STD ON)

target_link_libraries(
  centurion_command_exec
  PUBLIC centurion::activity centurion::async centurion::exec centurion::extension centurion::store
         centurion::recorded_launch
  PRIVATE centurion::options centurion::warnings etc::json)
