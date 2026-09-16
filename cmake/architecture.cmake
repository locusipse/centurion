include_guard(GLOBAL)

function(_centurion_collect_directory_targets directory output_variable)
  get_property(directory_targets DIRECTORY "${directory}" PROPERTY BUILDSYSTEM_TARGETS)
  set(collected_targets ${directory_targets})

  get_property(subdirectories DIRECTORY "${directory}" PROPERTY SUBDIRECTORIES)
  foreach(subdirectory IN LISTS subdirectories)
    _centurion_collect_directory_targets("${subdirectory}" nested_targets)
    list(APPEND collected_targets ${nested_targets})
  endforeach()

  list(REMOVE_DUPLICATES collected_targets)
  set(${output_variable}
      "${collected_targets}"
      PARENT_SCOPE)
endfunction()

function(_centurion_real_target target output_variable)
  get_target_property(aliased_target "${target}" ALIASED_TARGET)
  if(aliased_target)
    set(${output_variable}
        "${aliased_target}"
        PARENT_SCOPE)
  else()
    set(${output_variable}
        "${target}"
        PARENT_SCOPE)
  endif()
endfunction()

function(_centurion_target_dependencies target output_variable)
  get_target_property(link_libraries "${target}" LINK_LIBRARIES)
  if(NOT link_libraries)
    set(link_libraries "")
  endif()
  get_target_property(interface_link_libraries "${target}"
                      INTERFACE_LINK_LIBRARIES)
  if(interface_link_libraries)
    list(APPEND link_libraries ${interface_link_libraries})
  endif()

  set(dependencies "")
  foreach(link_item IN LISTS link_libraries)
    set(link_targets "")
    if(TARGET "${link_item}")
      list(APPEND link_targets "${link_item}")
    else()
      # Generator expressions remain in LINK_LIBRARIES at configure time.
      # Extract their target-shaped tokens so conditional or LINK_ONLY edges
      # cannot hide a project dependency from the architecture check.
      string(REGEX MATCHALL "[A-Za-z0-9_.+-]+(::[A-Za-z0-9_.+-]+)*"
             link_tokens "${link_item}")
      foreach(link_token IN LISTS link_tokens)
        if(TARGET "${link_token}")
          list(APPEND link_targets "${link_token}")
        endif()
      endforeach()
    endif()

    foreach(link_target IN LISTS link_targets)
      _centurion_real_target("${link_target}" dependency)
      if(dependency IN_LIST CENTURION_ARCHITECTURE_TARGETS)
        list(APPEND dependencies "${dependency}")
      endif()
    endforeach()
  endforeach()

  list(REMOVE_DUPLICATES dependencies)
  set(${output_variable}
      "${dependencies}"
      PARENT_SCOPE)
endfunction()

function(_centurion_find_dependency_path current target_set visited path output_variable)
  if(current IN_LIST target_set)
    list(APPEND path "${current}")
    set(${output_variable}
        "${path}"
        PARENT_SCOPE)
    return()
  endif()

  if(current IN_LIST visited)
    set(${output_variable}
        ""
        PARENT_SCOPE)
    return()
  endif()

  list(APPEND visited "${current}")
  list(APPEND path "${current}")
  _centurion_target_dependencies("${current}" dependencies)
  foreach(dependency IN LISTS dependencies)
    _centurion_find_dependency_path("${dependency}" "${target_set}" "${visited}"
                                     "${path}" dependency_path)
    if(dependency_path)
      set(${output_variable}
          "${dependency_path}"
          PARENT_SCOPE)
      return()
    endif()
  endforeach()

  set(${output_variable}
      ""
      PARENT_SCOPE)
endfunction()

function(_centurion_targets_below all_targets directory output_variable)
  cmake_path(NORMAL_PATH directory OUTPUT_VARIABLE normalized_directory)
  set(matching_targets "")
  foreach(target IN LISTS all_targets)
    get_target_property(target_source_directory "${target}" SOURCE_DIR)
    cmake_path(NORMAL_PATH target_source_directory OUTPUT_VARIABLE normalized_source_directory)
    cmake_path(IS_PREFIX normalized_directory "${normalized_source_directory}"
               NORMALIZE is_below_directory)
    if(is_below_directory)
      list(APPEND matching_targets "${target}")
    endif()
  endforeach()
  set(${output_variable}
      "${matching_targets}"
      PARENT_SCOPE)
endfunction()

function(_centurion_append_violation owner rule forbidden_targets output_variable)
  _centurion_target_dependencies("${owner}" direct_dependencies)
  foreach(dependency IN LISTS direct_dependencies)
    _centurion_find_dependency_path("${dependency}" "${forbidden_targets}" "" "${owner}"
                                     dependency_path)
    if(dependency_path)
      list(JOIN dependency_path " -> " formatted_path)
      set(violation "${rule}: ${formatted_path}")
      set(${output_variable}
          "${${output_variable}};${violation}"
          PARENT_SCOPE)
      return()
    endif()
  endforeach()
endfunction()

# Validate ADR-0010 target dependency boundaries against CMake's configured
# target graph. Call this after src/lib and src/cmd have been added.
function(centurion_assert_target_architecture)
  set(one_value_arguments SHARED_DIRECTORY CLI_DIRECTORY DAEMON_DIRECTORY
                          CLIENT_LIBRARY_DIRECTORY)
  set(multi_value_arguments CLIENT_EXECUTION_TARGETS)
  cmake_parse_arguments(PARSE_ARGV 0 ARG "" "${one_value_arguments}"
                        "${multi_value_arguments}")

  foreach(required_argument IN ITEMS SHARED_DIRECTORY CLI_DIRECTORY DAEMON_DIRECTORY)
    if(NOT ARG_${required_argument})
      message(FATAL_ERROR
              "centurion_assert_target_architecture requires ${required_argument}")
    endif()
  endforeach()

  _centurion_collect_directory_targets("${CMAKE_SOURCE_DIR}" all_targets)
  _centurion_targets_below("${all_targets}" "${ARG_SHARED_DIRECTORY}" shared_targets)
  _centurion_targets_below("${all_targets}" "${ARG_CLI_DIRECTORY}" cli_targets)
  _centurion_targets_below("${all_targets}" "${ARG_DAEMON_DIRECTORY}" daemon_targets)

  set(execution_targets "")
  foreach(target IN LISTS ARG_CLIENT_EXECUTION_TARGETS)
    if(NOT TARGET "${target}")
      message(FATAL_ERROR
              "Architecture guard names missing client execution target '${target}'")
    endif()
    _centurion_real_target("${target}" real_target)
    list(APPEND execution_targets "${real_target}")
  endforeach()

  set(violations "")
  set(command_targets ${cli_targets} ${daemon_targets})
  set(CENTURION_ARCHITECTURE_TARGETS ${shared_targets} ${command_targets})
  foreach(target IN LISTS shared_targets)
    _centurion_append_violation(
      "${target}" "shared-library target depends on command-owned target"
      "${command_targets}" violations)
  endforeach()
  foreach(target IN LISTS cli_targets)
    _centurion_append_violation(
      "${target}" "CLI target depends on daemon-private target"
      "${daemon_targets}" violations)
    _centurion_append_violation(
      "${target}" "CLI target depends on daemon execution component"
      "${execution_targets}" violations)
  endforeach()

  # The protocol client (task 6471, ADR-0042) must be free of execution
  # dependencies on its OWN terms, not merely because the one CLI target that
  # happens to consume it today has no other path to them. The CLI check above
  # already catches an execution dependency introduced transitively through
  # this library -- `centurion::client` is itself a shared target reachable
  # from `_centurion_target_dependencies`'s recursive walk -- but that
  # coverage is incidental to the CLI being its only consumer. A future
  # consumer (the independent-consumer fixture, a headless embedding host)
  # that links this library directly, bypassing the CLI entirely, would not be
  # checked at all without this rule naming the library's own directory.
  if(ARG_CLIENT_LIBRARY_DIRECTORY)
    _centurion_targets_below("${all_targets}" "${ARG_CLIENT_LIBRARY_DIRECTORY}"
                             client_library_targets)
    foreach(target IN LISTS client_library_targets)
      _centurion_append_violation(
        "${target}" "protocol-client target depends on daemon execution component"
        "${execution_targets}" violations)
    endforeach()
  endif()

  if(violations)
    list(REMOVE_DUPLICATES violations)
    list(JOIN violations "\n  - " formatted_violations)
    message(
      FATAL_ERROR
        "Centurion target architecture violations (ADR-0010):\n  - ${formatted_violations}\n"
        "Route CLI behavior through the shared protocol; keep command application targets below src/cmd.")
  endif()
endfunction()

# Assert that no target named in TARGETS can reach any target named in
# FORBIDDEN through its link closure (task 6738).
#
# `centurion_assert_target_architecture` above encodes ADR-0010's standing
# layering rules, which are properties of whole directories. This is the other
# shape of the same question: a *named* target that must stay free of a *named*
# library because a public claim depends on it. The claim here is
# `docs/library-consumption.md`'s -- that a registered integration reaches the
# liveness surface without linking `centurion::host` -- and the only way that
# claim can be evidence rather than an assertion in prose is for the build to
# fail when the edge appears. Compiling the integration-facing test target
# against `centurion::runtime` alone proves nothing on its own: the day
# `centurion::runtime` links `centurion::host` publicly, the target still
# compiles and the claim is silently false.
#
# The walk is a breadth-first sweep with a predecessor map rather than the
# depth-first path enumeration `centurion_assert_target_architecture` uses.
# That is not a style preference: this rule is applied to the *whole* project
# target graph rather than the architecture rule's filtered subset, and
# enumerating paths through a graph that dense does not terminate in any useful
# time. BFS visits each target once and still reports a concrete path, by
# walking the predecessors back from the forbidden target it reached.
#
# RULE is the human-readable rule name that prefixes the reported path.
function(centurion_assert_link_closure_excludes)
  set(one_value_arguments RULE)
  set(multi_value_arguments TARGETS FORBIDDEN)
  cmake_parse_arguments(PARSE_ARGV 0 ARG "" "${one_value_arguments}"
                        "${multi_value_arguments}")

  if(NOT ARG_TARGETS OR NOT ARG_FORBIDDEN)
    message(FATAL_ERROR
            "centurion_assert_link_closure_excludes requires TARGETS and FORBIDDEN")
  endif()
  if(NOT ARG_RULE)
    set(ARG_RULE "target depends on a forbidden library")
  endif()

  # The dependency walk filters to this set, so it has to name every project
  # target for the closure to be the whole closure rather than a sample of it.
  _centurion_collect_directory_targets("${CMAKE_SOURCE_DIR}" all_targets)
  set(CENTURION_ARCHITECTURE_TARGETS ${all_targets})

  set(forbidden_targets "")
  foreach(name IN LISTS ARG_FORBIDDEN)
    if(NOT TARGET "${name}")
      message(FATAL_ERROR
              "centurion_assert_link_closure_excludes names missing target '${name}'")
    endif()
    _centurion_real_target("${name}" real_forbidden)
    list(APPEND forbidden_targets "${real_forbidden}")
  endforeach()

  set(violations "")
  foreach(name IN LISTS ARG_TARGETS)
    if(NOT TARGET "${name}")
      message(FATAL_ERROR
              "centurion_assert_link_closure_excludes names missing target '${name}'")
    endif()
    _centurion_real_target("${name}" owner)

    set(visited "${owner}")
    set(frontier "${owner}")
    set(reached "")
    while(frontier)
      set(next_frontier "")
      foreach(current IN LISTS frontier)
        _centurion_target_dependencies("${current}" dependencies)
        foreach(dependency IN LISTS dependencies)
          if(dependency IN_LIST visited)
            continue()
          endif()
          list(APPEND visited "${dependency}")
          set("_predecessor_${dependency}" "${current}")
          if(dependency IN_LIST forbidden_targets)
            set(reached "${dependency}")
            break()
          endif()
          list(APPEND next_frontier "${dependency}")
        endforeach()
        if(reached)
          break()
        endif()
      endforeach()
      if(reached)
        break()
      endif()
      set(frontier ${next_frontier})
    endwhile()

    if(reached)
      set(path "${reached}")
      set(step "${reached}")
      while(NOT step STREQUAL owner)
        set(step "${_predecessor_${step}}")
        list(PREPEND path "${step}")
      endwhile()
      list(JOIN path " -> " formatted_path)
      list(APPEND violations "${ARG_RULE}: ${formatted_path}")
    endif()
  endforeach()

  if(violations)
    list(REMOVE_DUPLICATES violations)
    list(JOIN violations "\n  - " formatted_violations)
    message(
      FATAL_ERROR
        "Centurion link-closure violations:\n  - ${formatted_violations}\n"
        "Keep the forbidden library out of this target's link closure, or the public claim that depends on its absence is false."
    )
  endif()
endfunction()
