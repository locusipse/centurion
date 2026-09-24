add_library(centurion_exec STATIC)
add_library(centurion::exec ALIAS centurion_exec)

target_sources(centurion_exec PUBLIC FILE_SET CXX_MODULES FILES exec.cppm encoding.cppm policy.cppm)
target_sources(centurion_exec PRIVATE exec.cpp encoding.cpp policy.cpp telemetry.cpp)

set_target_properties(centurion_exec PROPERTIES CXX_MODULE_STD ON)

target_link_libraries(centurion_exec PRIVATE centurion::crypto centurion::options centurion::warnings etc::json uv_a)
