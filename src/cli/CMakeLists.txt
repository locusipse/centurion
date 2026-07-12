# ------------------------------------------------------------------------------
# centurion — the terminal client / CLI
# ------------------------------------------------------------------------------
add_library(centurion_cli_app STATIC)
add_library(centurion::cli_app ALIAS centurion_cli_app)

target_sources(
  centurion_cli_app
  PRIVATE app.cpp ingress.cpp
  PUBLIC FILE_SET CXX_MODULES FILES app.cppm
  PUBLIC FILE_SET HEADERS BASE_DIRS "${CMAKE_CURRENT_SOURCE_DIR}" FILES
         ingress.hpp)

# Opt this target into `import std;` (experimental gate set in the top-level
# CMakeLists.txt). Scoped here rather than globally so third-party libs aren't
# forced to consume the std module.
set_target_properties(centurion_cli_app PROPERTIES CXX_MODULE_STD ON)

# ingress.cpp is a plain (non-module) translation unit that bridges to the
# embedded Protobuf service; it must not consume the std module.
set_source_files_properties(ingress.cpp PROPERTIES CXX_MODULE_STD OFF)

target_link_libraries(
  centurion_cli_app
  PRIVATE centurion::service
          centurion::store
          centurion::notify
          centurion::options
          centurion::warnings)

add_executable(centurion-cli main.cpp)

target_link_libraries(
  centurion-cli
  PRIVATE centurion::cli_app
          centurion::options
          centurion::warnings)

# The binary is invoked as `centurion`, the project is also `centurion`,
# so name the target distinctly but ship the friendly command name.
set_target_properties(centurion-cli PROPERTIES OUTPUT_NAME centurion)

install(TARGETS centurion-cli RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
