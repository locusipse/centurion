# A source consumer must configure Centurion as a dependency, with both stock
# process edges disabled.  The script owns a separate build tree so its target
# names and dependency composition cannot be satisfied by this test project.
add_test(
  NAME centurion.source-consumer.runtime
  COMMAND
    "${CMAKE_COMMAND}"
    "-DCENTURION_SOURCE_DIR=${CENTURION_SOURCE_ROOT}"
    "-DCONSUMER_SOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}/fixture"
    "-DCONSUMER_BINARY_DIR=${CMAKE_CURRENT_BINARY_DIR}/fixture-build"
    "-DRESOURCE_PREFIX=${CMAKE_CURRENT_BINARY_DIR}/installed-prefix"
    "-DCENTURION_BUILD_DIR=${PROJECT_BINARY_DIR}"
    "-DINSTALL_DATADIR=${CMAKE_INSTALL_DATADIR}"
    "-DGENERATOR=${CMAKE_GENERATOR}"
    "-DCMAKE_C_COMPILER=${CMAKE_C_COMPILER}"
    "-DCMAKE_CXX_COMPILER=${CMAKE_CXX_COMPILER}"
    "-DCMAKE_CXX_FLAGS=${CMAKE_CXX_FLAGS}"
    "-DCMAKE_EXE_LINKER_FLAGS=${CMAKE_EXE_LINKER_FLAGS}"
    "-DCMAKE_CXX_STDLIB_MODULES_JSON=${CMAKE_CXX_STDLIB_MODULES_JSON}"
    "-DCMAKE_BUILD_TYPE=${CMAKE_BUILD_TYPE}"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/run_source_consumer.cmake")
set_tests_properties(
  centurion.source-consumer.runtime
  PROPERTIES LABELS "consumer;cmake;scenario-2648;scenario-2650;scenario-2651")

# Independent-consumer acceptance (scenario 2687, task 6477): the same
# source-consumption boundary as above, now proving the *whole* public
# composition -- a consumer-owned activity implementation registered through
# `centurion.extension`, a thin host that serves the owner-only Unix listener,
# and a separate caller process linking only `centurion::client`.
add_test(
  NAME centurion.source-consumer.independent-acceptance
  COMMAND
    "${CMAKE_COMMAND}"
    "-DCENTURION_SOURCE_DIR=${CENTURION_SOURCE_ROOT}"
    "-DCONSUMER_SOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}/extension_fixture"
    "-DCONSUMER_BINARY_DIR=${CMAKE_CURRENT_BINARY_DIR}/extension-fixture-build"
    "-DRESOURCE_PREFIX=${CMAKE_CURRENT_BINARY_DIR}/extension-installed-prefix"
    "-DCENTURION_BUILD_DIR=${PROJECT_BINARY_DIR}"
    "-DINSTALL_DATADIR=${CMAKE_INSTALL_DATADIR}"
    "-DGENERATOR=${CMAKE_GENERATOR}"
    "-DCMAKE_C_COMPILER=${CMAKE_C_COMPILER}"
    "-DCMAKE_CXX_COMPILER=${CMAKE_CXX_COMPILER}"
    "-DCMAKE_CXX_FLAGS=${CMAKE_CXX_FLAGS}"
    "-DCMAKE_EXE_LINKER_FLAGS=${CMAKE_EXE_LINKER_FLAGS}"
    "-DCMAKE_CXX_STDLIB_MODULES_JSON=${CMAKE_CXX_STDLIB_MODULES_JSON}"
    "-DCMAKE_BUILD_TYPE=${CMAKE_BUILD_TYPE}"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/run_extension_consumer.cmake")
set_tests_properties(
  centurion.source-consumer.independent-acceptance
  PROPERTIES LABELS "consumer;cmake;scenario-2687" TIMEOUT 1800)
