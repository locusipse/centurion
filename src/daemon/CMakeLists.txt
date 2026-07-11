# ------------------------------------------------------------------------------
# centuriond — the workflow agent runner daemon
# ------------------------------------------------------------------------------
add_executable(centuriond)

target_sources(
  centuriond
  PRIVATE main.cpp
  PRIVATE FILE_SET CXX_MODULES FILES app.cppm)

# Per-target include root, so sources can #include relative to src/daemon.
target_include_directories(centuriond PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})

# Opt this target into `import std;` (experimental gate set in the top-level
# CMakeLists.txt). Scoped here rather than globally so third-party libs aren't
# forced to consume the std module.
set_target_properties(centuriond PROPERTIES CXX_MODULE_STD ON)

target_link_libraries(
  centuriond
  PRIVATE centurion::engine
          centurion::protocol
          centurion::options
          centurion::warnings
          spdlog::spdlog
          simdjson::simdjson)

set_target_properties(centuriond PROPERTIES OUTPUT_NAME centuriond)

install(TARGETS centuriond RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
