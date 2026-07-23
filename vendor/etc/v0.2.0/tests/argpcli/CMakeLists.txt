add_executable(etc_argpcli_tests
  test_module.cpp
  test_name_path.cpp
  test_declaration.cpp
  test_input.cpp
  test_command_selection.cpp
  test_option_grammar.cpp
  test_positional_inherited.cpp
  test_parse_errors.cpp
  test_parse_state.cpp
  test_parser_robustness.cpp
  test_ordering_permutation.cpp
  test_conversion.cpp
  test_typed_result.cpp
  test_option_action.cpp
  test_boolean_count.cpp
  test_enforcement.cpp
  test_environment.cpp
  test_value_delimiter.cpp
  test_value_range.cpp
  test_driver.cpp
  test_dispatch.cpp
  test_help.cpp
  test_complete.cpp
  test_coverage_gaps.cpp
  allocation_guard.cpp
)

target_link_libraries(etc_argpcli_tests
  PRIVATE
    Catch2::Catch2WithMain
    etc::argpcli
)

target_compile_features(etc_argpcli_tests PRIVATE cxx_std_23)
target_compile_options(etc_argpcli_tests
  PRIVATE $<$<CXX_COMPILER_ID:Clang,AppleClang>:-Wno-c2y-extensions>)
set_target_properties(etc_argpcli_tests PROPERTIES CXX_MODULE_STD ON)

catch_discover_tests(etc_argpcli_tests)

# Harness self-check: a bare static_assert must fail with its marker, proving
# the marker grep in RunCompileFail.cmake can actually reject a false pass.
add_test(
  NAME argpcli_compile_fail_sentinel
  COMMAND
    "${CMAKE_COMMAND}"
    "-DETC_CXX_COMPILER=${CMAKE_CXX_COMPILER}"
    "-DETC_SOURCE=${CMAKE_CURRENT_SOURCE_DIR}/compile_fail/sentinel.cpp"
    "-DETC_MARKER=argpcli compile-fail sentinel"
    -P "${PROJECT_SOURCE_DIR}/cmake/RunCompileFail.cmake")

# Compile-fail fixtures. Each imports the real `etc.argpcli` module, violates
# exactly one rule, and must fail to compile with that rule-specific marker.
function(etc_argpcli_add_build_fail_test name source marker)
  add_library(${name}_obj OBJECT EXCLUDE_FROM_ALL "${source}")
  target_compile_features(${name}_obj PRIVATE cxx_std_23)
  target_link_libraries(${name}_obj PRIVATE etc::argpcli)
  set_target_properties(${name}_obj PROPERTIES CXX_MODULE_STD ON)
  add_test(
    NAME ${name}
    COMMAND
      "${CMAKE_COMMAND}"
      "-DETC_BINARY_DIR=${CMAKE_BINARY_DIR}"
      "-DETC_TARGET=${name}_obj"
      "-DETC_MARKER=${marker}"
      -P "${PROJECT_SOURCE_DIR}/cmake/RunBuildFail.cmake")
endfunction()

etc_argpcli_add_build_fail_test(
  argpcli_compile_fail_name_grammar
  "${CMAKE_CURRENT_SOURCE_DIR}/compile_fail/name_grammar.cpp"
  "argpcli name-path: malformed command name")
etc_argpcli_add_build_fail_test(
  argpcli_compile_fail_name_capacity
  "${CMAKE_CURRENT_SOURCE_DIR}/compile_fail/name_capacity.cpp"
  "argpcli name-path: name exceeds fixed_string capacity")
etc_argpcli_add_build_fail_test(
  argpcli_compile_fail_declaration_option_overflow
  "${CMAKE_CURRENT_SOURCE_DIR}/compile_fail/declaration_option_overflow.cpp"
  "argpcli declaration: too many options")
etc_argpcli_add_build_fail_test(
  argpcli_compile_fail_declaration_text_overflow
  "${CMAKE_CURRENT_SOURCE_DIR}/compile_fail/declaration_text_overflow.cpp"
  "argpcli declaration: text exceeds max_text")
etc_argpcli_add_build_fail_test(
  argpcli_compile_fail_declaration_node_overflow
  "${CMAKE_CURRENT_SOURCE_DIR}/compile_fail/declaration_node_overflow.cpp"
  "argpcli declaration: too many nodes")
etc_argpcli_add_build_fail_test(
  argpcli_compile_fail_declaration_name_grammar
  "${CMAKE_CURRENT_SOURCE_DIR}/compile_fail/declaration_name_grammar.cpp"
  "argpcli declaration: malformed name")
etc_argpcli_add_build_fail_test(
  argpcli_compile_fail_declaration_duplicate_option
  "${CMAKE_CURRENT_SOURCE_DIR}/compile_fail/declaration_duplicate_option.cpp"
  "argpcli declaration: duplicate option name")
etc_argpcli_add_build_fail_test(
  argpcli_compile_fail_declaration_duplicate_command
  "${CMAKE_CURRENT_SOURCE_DIR}/compile_fail/declaration_duplicate_command.cpp"
  "argpcli declaration: duplicate command name")
etc_argpcli_add_build_fail_test(
  argpcli_compile_fail_declaration_path_option_collision
  "${CMAKE_CURRENT_SOURCE_DIR}/compile_fail/declaration_path_option_collision.cpp"
  "argpcli declaration: option collides along invocation path")
etc_argpcli_add_build_fail_test(
  argpcli_compile_fail_declaration_visibility
  "${CMAKE_CURRENT_SOURCE_DIR}/compile_fail/declaration_visibility.cpp"
  "argpcli declaration: incoherent visibility")
etc_argpcli_add_build_fail_test(
  argpcli_compile_fail_declaration_positional_order
  "${CMAKE_CURRENT_SOURCE_DIR}/compile_fail/declaration_positional_order.cpp"
  "argpcli declaration: positional ordering")
etc_argpcli_add_build_fail_test(
  argpcli_compile_fail_declaration_option_action
  "${CMAKE_CURRENT_SOURCE_DIR}/compile_fail/declaration_option_action.cpp"
  "argpcli declaration: incoherent option action")
etc_argpcli_add_build_fail_test(
  argpcli_compile_fail_declaration_default_value
  "${CMAKE_CURRENT_SOURCE_DIR}/compile_fail/declaration_default_value.cpp"
  "argpcli declaration: incoherent default value")
etc_argpcli_add_build_fail_test(
  argpcli_compile_fail_declaration_value_delimiter
  "${CMAKE_CURRENT_SOURCE_DIR}/compile_fail/declaration_value_delimiter.cpp"
  "argpcli declaration: delimiter on non-append option")
etc_argpcli_add_build_fail_test(
  argpcli_compile_fail_declaration_range_kind
  "${CMAKE_CURRENT_SOURCE_DIR}/compile_fail/declaration_range_kind.cpp"
  "argpcli declaration: range on non-integer value kind")
etc_argpcli_add_build_fail_test(
  argpcli_compile_fail_declaration_range_order
  "${CMAKE_CURRENT_SOURCE_DIR}/compile_fail/declaration_range_order.cpp"
  "argpcli declaration: minimum exceeds maximum")
etc_argpcli_add_build_fail_test(
  argpcli_compile_fail_declaration_constraint_reference
  "${CMAKE_CURRENT_SOURCE_DIR}/compile_fail/declaration_constraint_reference.cpp"
  "argpcli declaration: invalid constraint reference")
etc_argpcli_add_build_fail_test(
  argpcli_compile_fail_declaration_completion
  "${CMAKE_CURRENT_SOURCE_DIR}/compile_fail/declaration_completion.cpp"
  "argpcli declaration: incoherent completion metadata")
etc_argpcli_add_build_fail_test(
  argpcli_compile_fail_declaration_completion_provider
  "${CMAKE_CURRENT_SOURCE_DIR}/compile_fail/declaration_completion_provider.cpp"
  "argpcli declaration: malformed completion provider")
etc_argpcli_add_build_fail_test(
  argpcli_compile_fail_declaration_generated_name
  "${CMAKE_CURRENT_SOURCE_DIR}/compile_fail/declaration_generated_name.cpp"
  "argpcli declaration: generated name collision")
etc_argpcli_add_build_fail_test(
  argpcli_compile_fail_declaration_negation
  "${CMAKE_CURRENT_SOURCE_DIR}/compile_fail/declaration_negation.cpp"
  "argpcli declaration: incoherent boolean negation")
etc_argpcli_add_build_fail_test(
  argpcli_compile_fail_declaration_negation_capacity
  "${CMAKE_CURRENT_SOURCE_DIR}/compile_fail/declaration_negation_capacity.cpp"
  "argpcli declaration: negation exceeds max_text")
etc_argpcli_add_build_fail_test(
  argpcli_compile_fail_declaration_generated_path_collision
  "${CMAKE_CURRENT_SOURCE_DIR}/compile_fail/declaration_generated_path_collision.cpp"
  "argpcli declaration: generated option collides along invocation path")
etc_argpcli_add_build_fail_test(
  argpcli_compile_fail_typed_result_command_index
  "${CMAKE_CURRENT_SOURCE_DIR}/compile_fail/typed_result_command_index.cpp"
  "argpcli typed result: command index out of range")
etc_argpcli_add_build_fail_test(
  argpcli_compile_fail_typed_result_option_index
  "${CMAKE_CURRENT_SOURCE_DIR}/compile_fail/typed_result_option_index.cpp"
  "argpcli typed result: option index out of range")
etc_argpcli_add_build_fail_test(
  argpcli_compile_fail_typed_result_positional_index
  "${CMAKE_CURRENT_SOURCE_DIR}/compile_fail/typed_result_positional_index.cpp"
  "argpcli typed result: positional index out of range")
etc_argpcli_add_build_fail_test(
  argpcli_compile_fail_dispatch_unknown_path
  "${CMAKE_CURRENT_SOURCE_DIR}/compile_fail/dispatch_unknown_path.cpp"
  "argpcli dispatch: unknown command path")
etc_argpcli_add_build_fail_test(
  argpcli_compile_fail_dispatch_empty_tree
  "${CMAKE_CURRENT_SOURCE_DIR}/compile_fail/find_command_empty_tree.cpp"
  "argpcli dispatch: empty tree")
etc_argpcli_add_build_fail_test(
  argpcli_compile_fail_help_page_out_of_range
  "${CMAKE_CURRENT_SOURCE_DIR}/compile_fail/help_page_out_of_range.cpp"
  "argpcli help: command index out of range")

if(ETC_ENABLE_FUZZERS)
  add_executable(etc_argpcli_fuzzer_token
    "${CMAKE_CURRENT_SOURCE_DIR}/fuzz/token_fuzzer.cpp")
  target_compile_features(etc_argpcli_fuzzer_token PRIVATE cxx_std_23)

  # When the build already carries sanitizers globally (the `asan` preset), add
  # only the fuzzer instrumentation on top; otherwise the target supplies the
  # whole set itself so the harness is still usable from a plain build.
  if(ETC_ENABLE_SANITIZERS)
    set(ETC_FUZZ_SANITIZERS fuzzer)
  else()
    set(ETC_FUZZ_SANITIZERS fuzzer,address,undefined)
  endif()
  target_compile_options(etc_argpcli_fuzzer_token PRIVATE -fsanitize=${ETC_FUZZ_SANITIZERS})
  target_link_options(etc_argpcli_fuzzer_token PRIVATE -fsanitize=${ETC_FUZZ_SANITIZERS})

  target_link_libraries(etc_argpcli_fuzzer_token PRIVATE etc::argpcli)
  set_target_properties(etc_argpcli_fuzzer_token PROPERTIES CXX_MODULE_STD ON)

  # A bounded, deterministic gate: a fixed seed and a fixed run count make a
  # failure reproducible and keep the suite's wall clock predictable, while the
  # dictionary lets those runs assemble real command lines instead of rediscovering
  # token boundaries. Exploratory fuzzing is the same binary with a larger
  # -runs/-max_total_time and no -seed; raise ETC_FUZZ_RUNS to deepen the gate.
  set(ETC_FUZZ_RUNS 100000 CACHE STRING "libFuzzer iterations run by the argpcli fuzz gate")
  add_test(
    NAME argpcli_fuzz_token
    COMMAND etc_argpcli_fuzzer_token
      "-dict=${CMAKE_CURRENT_SOURCE_DIR}/fuzz/argpcli.dict"
      "-runs=${ETC_FUZZ_RUNS}"
      -max_len=192
      -seed=1
      -print_final_stats=1)
  # A crash writes its artifact into the build directory and fails the gate.
  set_tests_properties(argpcli_fuzz_token PROPERTIES
    LABELS fuzz
    TIMEOUT 300
    WORKING_DIRECTORY "${CMAKE_BINARY_DIR}")
endif()
