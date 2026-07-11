add_library(centurion_catch2_compat INTERFACE)
target_compile_options(
  centurion_catch2_compat
  INTERFACE
    $<$<OR:$<CXX_COMPILER_ID:Clang>,$<CXX_COMPILER_ID:AppleClang>>:-Wno-c2y-extensions>)

list(APPEND CMAKE_MODULE_PATH "${Catch2_SOURCE_DIR}/extras")
include(Catch)

add_subdirectory(store)
add_subdirectory(service)
add_subdirectory(async)
add_subdirectory(notify)
add_subdirectory(activity)
add_subdirectory(workflow)
add_subdirectory(lua)

if(TARGET centurion_daemon_app)
  add_subdirectory(daemon)
endif()
