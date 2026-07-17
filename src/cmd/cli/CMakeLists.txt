# ------------------------------------------------------------------------------
# centurion — the terminal client / CLI
# ------------------------------------------------------------------------------
add_library(centurion_cli_app STATIC)
add_library(centurion::cli_app ALIAS centurion_cli_app)

target_sources(
  centurion_cli_app
  PRIVATE app.cpp console_controller.cpp console_ingress.cpp ingress.cpp
          linked_run_observers.cpp repl.cpp tcp_ingress.cpp tui_controls.cpp
          tui_runtime.cpp tui_state.cpp tui_theme.cpp tui_view.cpp
  PUBLIC FILE_SET CXX_MODULES FILES app.cppm console_controller.cppm
         linked_run_observers.cppm local_controls.cppm repl.cppm
         tui_controls.cppm tui_runtime.cppm tui_state.cppm tui_theme.cppm tui_view.cppm
  PUBLIC FILE_SET HEADERS BASE_DIRS "${CMAKE_CURRENT_SOURCE_DIR}" FILES
         console_ingress.hpp ingress.hpp tcp_ingress.hpp)

# Opt this target into `import std;` (experimental gate set in the top-level
# CMakeLists.txt). Scoped here rather than globally so third-party libs aren't
# forced to consume the std module.
set_target_properties(centurion_cli_app PROPERTIES CXX_MODULE_STD ON)

# ingress.cpp / tcp_ingress.cpp are plain (non-module) translation units that
# define the CLI error surface and loopback TCP transport respectively; neither
# may consume the std module.
set_source_files_properties(console_ingress.cpp ingress.cpp tcp_ingress.cpp
                            PROPERTIES CXX_MODULE_STD OFF)

target_link_libraries(
  centurion_cli_app
  PRIVATE centurion_protocol_generated
          centurion::argparse
          centurion::async
          centurion::config
          centurion::crypto
          centurion::identity
          centurion::options
          centurion::warnings
          ftxui::component)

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
