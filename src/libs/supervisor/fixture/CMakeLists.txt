# A scriptable program for the supervisor's tests (ADR-0060 section 5): it does what its flags say, in order, and
# needs no shell, network or vendor binary.
centurion_add_executable(centurion_supervisor_fixture
  LAYER tool
  ENTRY main.cpp
  OUTPUT_NAME supervisor-fixture)

# The fixture runs under an exact, often empty, environment and its tests compare its streams byte for byte. A
# sanitizer runtime writes warnings to stderr when it finds no PATH, so the fixture is built without one.
if(CENTURION_SANITIZER)
  foreach(property COMPILE_OPTIONS INTERFACE_COMPILE_OPTIONS LINK_OPTIONS INTERFACE_LINK_OPTIONS)
    get_target_property(options centurion_supervisor_fixture ${property})
    if(options)
      list(FILTER options EXCLUDE REGEX "^-fsanitize|^-fno-omit-frame-pointer|^-fno-sanitize")
      set_property(TARGET centurion_supervisor_fixture PROPERTY ${property} "${options}")
    endif()
  endforeach()
endif()
