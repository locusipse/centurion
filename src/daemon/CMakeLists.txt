# ------------------------------------------------------------------------------
# centuriond — the workflow agent runner daemon
# ------------------------------------------------------------------------------
add_library(centurion_daemon_app STATIC)
add_library(centurion::daemon_app ALIAS centurion_daemon_app)

target_sources(
  centurion_daemon_app
  PRIVATE app.cpp
  PUBLIC FILE_SET CXX_MODULES FILES app.cppm)

set_target_properties(centurion_daemon_app PROPERTIES CXX_MODULE_STD ON)

target_compile_definitions(
  centurion_daemon_app
  PRIVATE CENTURION_MIGRATIONS="${PROJECT_SOURCE_DIR}/migrations")

target_link_libraries(
  centurion_daemon_app
  PUBLIC centurion::activity centurion::async centurion::protocol
         centurion::store centurion::workflow centurion::lua
  PRIVATE centurion::options centurion::warnings spdlog::spdlog)

add_executable(centuriond main.cpp)

# Opt this target into `import std;` (experimental gate set in the top-level
# CMakeLists.txt). Scoped here rather than globally so third-party libs aren't
# forced to consume the std module.
set_target_properties(centuriond PROPERTIES CXX_MODULE_STD ON)

target_link_libraries(
  centuriond
  PRIVATE centurion::daemon_app
          centurion::options
          centurion::warnings)

set_target_properties(centuriond PROPERTIES OUTPUT_NAME centuriond)

install(TARGETS centuriond RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
