# The `centurion` binary: the engine's runtime with Centurion's activities (ADR-0058).
centurion_add_executable(centurion
  LAYER cmd
  ENTRY main.cpp
  OUTPUT_NAME centurion
  INTERFACES application.cppm
  SOURCES application.cpp
  DEPS
    centurion::host
    centurion_engine::cli
    centurion_engine::version)

foreach(target centurion centurion_tests)
  if(TARGET ${target})
    target_compile_definitions(${target} PRIVATE CENTURION_VERSION="${PROJECT_VERSION}")
  endif()
endforeach()
