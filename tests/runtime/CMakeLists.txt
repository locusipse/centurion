add_executable(centurion_runtime_policy_tests runtime_policy_tests.cpp)

set_target_properties(centurion_runtime_policy_tests PROPERTIES CXX_MODULE_STD ON)

target_link_libraries(
  centurion_runtime_policy_tests
  PRIVATE centurion::runtime_policy centurion::warnings Catch2::Catch2WithMain centurion_catch2_compat)

catch_discover_tests(
  centurion_runtime_policy_tests
  TEST_PREFIX "centurion.runtime_policy."
  PROPERTIES LABELS "runtime;configuration;budget")

# ADR-0052's composition seam: the fast in-tree controls for what a supplied
# extension registry adds and what an unset one must leave untouched. This is
# deliberately not left to `tests/source_consumer`'s independent-acceptance
# scenario alone -- that scenario costs a second full Centurion build, so it is
# the wrong place for the regression control on a public configuration field.
add_executable(centurion_extension_composition_tests extension_composition_tests.cpp)

set_target_properties(centurion_extension_composition_tests PROPERTIES CXX_MODULE_STD ON)

target_compile_definitions(
  centurion_extension_composition_tests
  PRIVATE CENTURION_MIGRATIONS="${PROJECT_SOURCE_DIR}/migrations")

target_link_libraries(
  centurion_extension_composition_tests
  PRIVATE centurion::runtime centurion::extension centurion::activity centurion::async centurion::runtime_policy
          centurion::store centurion::options centurion::warnings Catch2::Catch2WithMain centurion_catch2_compat)

catch_discover_tests(
  centurion_extension_composition_tests
  TEST_PREFIX "centurion.runtime.extension-composition."
  PROPERTIES LABELS "runtime;extension;composition;adr-0052;integration")

# Task 6738's integration-facing half. This target links `centurion::runtime`
# and `centurion::extension` and deliberately nothing host-side, because the
# public claim under test is that a registered integration reaches the liveness
# surface without linking `centurion::host`. The guard below is what turns that
# into evidence: the day the edge appears -- directly or through any transitive
# link -- configuration fails here with the path that introduced it, instead of
# this target continuing to compile while the claim quietly becomes false.
# `tests/architecture`'s `liveness-to-host` case is the guard's own positive
# control, wiring the forbidden edge one hop away and asserting the diagnostic.
add_executable(centurion_liveness_surface_tests liveness_surface_tests.cpp)

set_target_properties(centurion_liveness_surface_tests PROPERTIES CXX_MODULE_STD ON)

target_link_libraries(
  centurion_liveness_surface_tests
  PRIVATE centurion::runtime centurion::extension centurion::options centurion::warnings Catch2::Catch2WithMain
          centurion_catch2_compat)

centurion_assert_link_closure_excludes(
  RULE "integration-facing target depends on the host retirement library"
  TARGETS centurion_liveness_surface_tests
  FORBIDDEN centurion::host)

catch_discover_tests(
  centurion_liveness_surface_tests
  TEST_PREFIX "centurion.runtime.liveness-surface."
  PROPERTIES LABELS "runtime;liveness;composition;host-free")

# The other half: the same surface bound to the registry `centurion::host`
# already builds, so the exposure is shown to drive the built lifecycle rather
# than a second implementation of one. This target links the host library on
# purpose -- it stands in for the composition root, which ADR-0053 has still to
# name.
add_executable(centurion_liveness_composition_tests liveness_composition_tests.cpp)

set_target_properties(centurion_liveness_composition_tests PROPERTIES CXX_MODULE_STD ON)

target_compile_definitions(
  centurion_liveness_composition_tests
  PRIVATE CENTURION_MIGRATIONS="${PROJECT_SOURCE_DIR}/migrations")

target_link_libraries(
  centurion_liveness_composition_tests
  PRIVATE centurion::runtime centurion::host centurion::store centurion::options centurion::warnings
          Catch2::Catch2WithMain centurion_catch2_compat)

catch_discover_tests(
  centurion_liveness_composition_tests
  TEST_PREFIX "centurion.runtime.liveness-composition."
  PROPERTIES LABELS "runtime;liveness;composition;host;adr-0050")

# ------------------------------------------------------------------------------
# The journaled Lua liveness hold (task 6739, ADR-0054). This target drives real
# durable history, a real workflow worker over the real `lua-5.5-v4` evaluator,
# and the real `host::liveness_registry` -- because the property under test is
# that a *counted, not deduplicated* registry ends up holding exactly one hold
# across a real replay, which no fake registry can establish.
#
# The prefix carries `liveness` by construction, so the profile's existing
# `ctest --preset asan -R liveness` row exercises it. Task 6789 recorded what
# happens when a sanitizer-relevant suite matches no row: the guard never runs.
# ------------------------------------------------------------------------------
add_executable(centurion_liveness_journal_tests liveness_journal_tests.cpp)

set_target_properties(centurion_liveness_journal_tests PROPERTIES CXX_MODULE_STD ON)

target_compile_definitions(
  centurion_liveness_journal_tests
  PRIVATE CENTURION_MIGRATIONS="${PROJECT_SOURCE_DIR}/migrations")

target_link_libraries(
  centurion_liveness_journal_tests
  PRIVATE centurion::runtime centurion::host centurion::store centurion::workflow centurion::lua centurion::crypto
          centurion::async centurion::runtime_policy centurion::options centurion::warnings SQLite::SQLite3
          Catch2::Catch2WithMain
          centurion_catch2_compat)

catch_discover_tests(
  centurion_liveness_journal_tests
  TEST_PREFIX "centurion.runtime.liveness-journal."
  PROPERTIES LABELS "runtime;liveness;journal;durable;adr-0054")
