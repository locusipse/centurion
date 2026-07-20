if(NOT TARGET etc_config)

add_library(etc_config)
add_library(etc::config ALIAS etc_config)

target_sources(etc_config
  PUBLIC
    FILE_SET CXX_MODULES FILES
      config.cppm
      error.cppm
      schema.cppm
      loader.cppm
)
target_sources(etc_config PRIVATE loader.cpp)

target_compile_features(etc_config PUBLIC cxx_std_23)
set_target_properties(etc_config PROPERTIES CXX_MODULE_STD ON)

target_link_libraries(etc_config
  PUBLIC etc::error
  PUBLIC etc::json
)

endif()
