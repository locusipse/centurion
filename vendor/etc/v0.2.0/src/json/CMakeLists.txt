if(NOT TARGET etc_json)

add_library(etc_json)
add_library(etc::json ALIAS etc_json)

target_sources(etc_json
  PUBLIC
    FILE_SET CXX_MODULES FILES
      json.cppm
)
target_sources(etc_json PRIVATE json.cpp)

target_compile_features(etc_json PUBLIC cxx_std_23)
set_target_properties(etc_json PROPERTIES CXX_MODULE_STD ON)

target_link_libraries(etc_json
  PUBLIC etc::error
  PRIVATE simdjson::simdjson
)

endif()
