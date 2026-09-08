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
