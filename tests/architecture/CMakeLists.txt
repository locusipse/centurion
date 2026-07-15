foreach(case_name IN ITEMS shared-to-command cli-to-daemon cli-to-store
                           cli-to-workflow cli-to-model cli-to-activity)
  add_test(
    NAME "centurion.architecture.${case_name}"
    COMMAND
      "${CMAKE_COMMAND}"
      "-DCASE=${case_name}"
      "-DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}/fixture"
      "-DBINARY_DIR=${CMAKE_CURRENT_BINARY_DIR}/${case_name}"
      "-P" "${CMAKE_CURRENT_SOURCE_DIR}/expect_configure_failure.cmake")
  set_tests_properties("centurion.architecture.${case_name}"
                       PROPERTIES LABELS "architecture;cmake")
endforeach()
