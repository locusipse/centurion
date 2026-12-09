# The process supervisor (ADR-0087 section 5): a blocking primitive that runs one command in its own process group
# under a deadline and returns bounded, scrubbed, encoded output. A library with no policy, daemon or event loop.
centurion_add_module(supervisor
  LAYER lib
  INTERFACES supervisor.cppm encoding.cppm
  SOURCES supervisor.cpp encoding.cpp)

add_subdirectory(fixture)

# The tests run the fixture tool; the build order is not a link edge.
if(TARGET centurion_supervisor_tests)
  add_dependencies(centurion_supervisor_tests centurion_supervisor_fixture)
  target_compile_definitions(centurion_supervisor_tests PRIVATE
    CENTURION_SUPERVISOR_FIXTURE="$<TARGET_FILE:centurion_supervisor_fixture>")
endif()
