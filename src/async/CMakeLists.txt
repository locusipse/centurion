add_library(centurion_async STATIC)
add_library(centurion::async ALIAS centurion_async)

target_sources(centurion_async PUBLIC FILE_SET CXX_MODULES FILES async.cppm)
target_sources(centurion_async PRIVATE async.cpp)

set_target_properties(centurion_async PROPERTIES CXX_MODULE_STD ON)

target_link_libraries(centurion_async PRIVATE centurion::options
                                              centurion::warnings uv_a)
