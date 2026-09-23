add_library(centurion_exec STATIC)
add_library(centurion::exec ALIAS centurion_exec)

target_sources(centurion_exec PUBLIC FILE_SET CXX_MODULES FILES exec.cppm)
target_sources(centurion_exec PRIVATE exec.cpp)

set_target_properties(centurion_exec PROPERTIES CXX_MODULE_STD ON)

target_link_libraries(centurion_exec PRIVATE centurion::options centurion::warnings uv_a)
