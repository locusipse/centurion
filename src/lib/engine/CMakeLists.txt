# ------------------------------------------------------------------------------
# centurion::engine — core engine library.
#
# A pure C++ module (no headers) consumed by the daemon and CLI. The module
# interface is exposed as a PUBLIC CXX_MODULES file set so that any target which
# links this library can `import centurion.engine`.
# ------------------------------------------------------------------------------
add_library(centurion_engine STATIC)
add_library(centurion::engine ALIAS centurion_engine)

target_sources(centurion_engine PUBLIC FILE_SET CXX_MODULES FILES engine.cppm error.cppm)

# Module *implementation* units are ordinary sources, not part of the
# CXX_MODULES file set (that's only for interface units / partitions).
target_sources(centurion_engine PRIVATE engine.cpp)

# The engine uses `import std;` (experimental gate set in the top-level
# CMakeLists.txt); opt in per target, as the executables do.
set_target_properties(centurion_engine PROPERTIES CXX_MODULE_STD ON)

target_link_libraries(centurion_engine PRIVATE centurion::options centurion::warnings)
