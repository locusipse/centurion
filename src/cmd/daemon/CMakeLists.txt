# ------------------------------------------------------------------------------
# centuriond — the workflow agent runner daemon.
#
# model/ owns the `centurion.daemon.model` module. service/ owns the
# `centurion::service` handlers and the transport adapter, and
# is the documented modules-first exception (generated Protobuf headers cannot
# compile in a module unit; see service/CMakeLists.txt). engine/ owns the
# `centurion.daemon` module: the composition root and lifecycle API. main.cpp is
# the process entry point and the only daemon translation unit outside a module.
# ------------------------------------------------------------------------------
add_subdirectory(service)
add_subdirectory(model)
add_subdirectory(engine)

add_executable(centuriond main.cpp)

# Opt this target into `import std;` (experimental gate set in the top-level
# CMakeLists.txt). Scoped here rather than globally so third-party libs aren't
# forced to consume the std module.
set_target_properties(centuriond PROPERTIES CXX_MODULE_STD ON)

target_link_libraries(
  centuriond
  PRIVATE centurion::daemon_app
          centurion::argparse
          centurion::config
          centurion::log
          centurion::protocol
          centurion::options
          centurion::warnings)

set_target_properties(centuriond PROPERTIES OUTPUT_NAME centuriond)

install(TARGETS centuriond RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
