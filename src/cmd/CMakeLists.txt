# User-facing commands are optional, but share the libraries above.
if(CENTURION_BUILD_DAEMON)
  add_subdirectory(daemon)
endif()

if(CENTURION_BUILD_CLI)
  add_subdirectory(cli)
endif()
