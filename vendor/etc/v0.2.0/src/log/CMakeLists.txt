if(NOT TARGET etc_log)

add_library(etc_log)
add_library(etc::log ALIAS etc_log)

target_sources(etc_log
  PUBLIC
    FILE_SET CXX_MODULES FILES
      log.cppm
)
target_sources(etc_log PRIVATE log.cpp)

target_compile_features(etc_log PUBLIC cxx_std_23)
set_target_properties(etc_log PROPERTIES CXX_MODULE_STD ON)

target_link_libraries(etc_log
  PRIVATE
    spdlog::spdlog
    etc::json
)

endif()
