foreach(case_name IN ITEMS shared-to-command cli-to-daemon cli-to-store
                           cli-to-workflow cli-to-model cli-to-activity
                           client-to-store client-to-workflow client-to-model
                           client-to-activity liveness-to-host client-to-host
                           cli-to-host)
  add_test(
    NAME "centurion.architecture.${case_name}"
    COMMAND
      "${CMAKE_COMMAND}"
      "-DCASE=${case_name}"
      "-DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}/fixture"
      "-DBINARY_DIR=${CMAKE_CURRENT_BINARY_DIR}/${case_name}"
      "-DGENERATOR=${CMAKE_GENERATOR}"
      "-P" "${CMAKE_CURRENT_SOURCE_DIR}/expect_configure_failure.cmake")
  set_tests_properties("centurion.architecture.${case_name}"
                       PROPERTIES LABELS "architecture;cmake")
endforeach()

add_test(
  NAME centurion.install.reversible-migrations
  COMMAND
    "${CMAKE_COMMAND}"
    "-DBUILD_DIR=${PROJECT_BINARY_DIR}"
    "-DINSTALL_DATADIR=${CMAKE_INSTALL_DATADIR}"
    "-DSTAGING_DIR=${CMAKE_CURRENT_BINARY_DIR}/installed-prefix"
    "-DMIGRATION_SOURCE_DIR=${PROJECT_SOURCE_DIR}/migrations"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/verify_installed_migrations.cmake")
set_tests_properties(centurion.install.reversible-migrations
                     PROPERTIES LABELS "architecture;cmake;install;migration")

# The ADR ratification convention (docs/adr/README.md) is checkable: the check
# verifies that every ADR's acceptance record is internally coherent and
# indexed under a parenthetical that repeats it. Its companion self-test
# replays the same rule engine over synthetic ADRs with exactly asserted
# findings — one control per rule — and then runs the check's own main path
# over those fixtures, asserting a violating tree exits non-zero and a clean
# one exits zero. A rule that stops firing, or a failure path that stops
# failing, fails here rather than passing quietly.
add_test(NAME centurion.docs.adr-ratification
         COMMAND sh "${CMAKE_SOURCE_DIR}/scripts/check-adr-ratification.sh")
set_tests_properties(centurion.docs.adr-ratification
                     PROPERTIES LABELS "architecture;docs;adr")

add_test(
  NAME centurion.docs.adr-ratification.self-test
  COMMAND sh "${CMAKE_SOURCE_DIR}/scripts/check-adr-ratification.sh"
          --self-test)
set_tests_properties(centurion.docs.adr-ratification.self-test
                     PROPERTIES LABELS "architecture;docs;adr")
