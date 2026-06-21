# ------------------------------------------------------------------------------
# centurion — the terminal client / CLI
# ------------------------------------------------------------------------------
add_executable(centurion-cli)

target_sources(
  centurion-cli
  PRIVATE main.cpp
  PRIVATE FILE_SET CXX_MODULES FILES app.cppm)

# Per-target include root, so sources can #include relative to src/cli.
target_include_directories(centurion-cli PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})

# Opt this target into `import std;` (experimental gate set in the top-level
# CMakeLists.txt). Scoped here rather than globally so third-party libs aren't
# forced to consume the std module.
set_target_properties(centurion-cli PROPERTIES CXX_MODULE_STD ON)

target_link_libraries(
  centurion-cli
  PRIVATE centurion::engine
          centurion::options
          centurion::warnings
          spdlog::spdlog
          simdjson::simdjson)

# The binary is invoked as `centurion`, the project is also `centurion`,
# so name the target distinctly but ship the friendly command name.
set_target_properties(centurion-cli PROPERTIES OUTPUT_NAME centurion)

install(TARGETS centurion-cli RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
