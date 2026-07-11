add_library(centurion_http STATIC)
add_library(centurion::http ALIAS centurion_http)

target_sources(centurion_http PUBLIC FILE_SET CXX_MODULES FILES http.cppm sse.cppm)
target_sources(centurion_http PRIVATE http.cpp sse.cpp)

set_target_properties(centurion_http PROPERTIES CXX_MODULE_STD ON)

target_link_libraries(
  centurion_http
  PRIVATE centurion::async centurion::options centurion::warnings uv_a
          CURL::libcurl)
