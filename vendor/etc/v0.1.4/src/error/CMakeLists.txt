if(NOT TARGET etc_error)

add_library(etc_error)
add_library(etc::error ALIAS etc_error)

target_sources(etc_error
  PUBLIC
    FILE_SET CXX_MODULES FILES
      error.cppm
)

target_compile_features(etc_error PUBLIC cxx_std_23)
set_target_properties(etc_error PROPERTIES CXX_MODULE_STD ON)

endif()
