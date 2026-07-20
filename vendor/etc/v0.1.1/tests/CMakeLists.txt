list(APPEND CMAKE_MODULE_PATH ${Catch2_SOURCE_DIR}/extras)
include(Catch)

add_subdirectory(error)
add_subdirectory(config)
add_subdirectory(argpcli)
add_subdirectory(log)
add_subdirectory(json)
