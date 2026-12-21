# Self-test of cmake/architecture.cmake. Each case configures a small project of interface libraries that follows
# the naming of cmake/targets.cmake: the target is centurion_<name>, registered with the checker, and consumers link
# the alias centurion::<name>. The check must see an edge made through the alias.
#
# Usage: cmake -DWORK_DIR=<scratch directory> -P scripts/test-architecture.cmake
cmake_minimum_required(VERSION 3.28)

if(NOT WORK_DIR)
  message(FATAL_ERROR "usage: cmake -DWORK_DIR=<dir> -P test-architecture.cmake")
endif()
cmake_path(ABSOLUTE_PATH CMAKE_CURRENT_LIST_DIR NORMALIZE OUTPUT_VARIABLE _here)
set(_architecture "${_here}/../cmake/architecture.cmake")
cmake_path(NORMAL_PATH _architecture)

# A fixture's CMakeLists.txt: the project, the checker, the helper that makes a module the way targets.cmake does, then
# the case's own lines, then the check.
set(_prologue [=[
cmake_minimum_required(VERSION 3.28)
project(fixture LANGUAGES NONE)
include("@ARCHITECTURE@")

function(fixture_module name layer domain)
  set(target "centurion_${name}")
  add_library("${target}" INTERFACE)
  add_library("centurion::${name}" ALIAS "${target}")
  centurion_register_target("${target}" "${layer}")
  if(domain)
    set_property(TARGET "${target}" PROPERTY CENTURION_DOMAIN "${domain}")
  endif()
endfunction()

]=])
set(_epilogue "\ncenturion_check_architecture()\n")

# Configures a fixture whose body is `body`. The configure must succeed when `expect` is OK, and fail with output
# matching `regex` when it is FAIL. Each failed expectation is reported and fails the script at its end.
function(run_case case expect regex body)
  string(MAKE_C_IDENTIFIER "${case}" leaf)
  set(dir "${WORK_DIR}/${leaf}")
  file(REMOVE_RECURSE "${dir}")
  file(MAKE_DIRECTORY "${dir}")
  string(REPLACE "@ARCHITECTURE@" "${_architecture}" prologue "${_prologue}")
  file(WRITE "${dir}/CMakeLists.txt" "${prologue}${body}${_epilogue}")
  execute_process(COMMAND "${CMAKE_COMMAND}" -S "${dir}" -B "${dir}/build"
    RESULT_VARIABLE result OUTPUT_VARIABLE out ERROR_VARIABLE err)
  set(all "${out}${err}")
  if(expect STREQUAL "OK" AND NOT result EQUAL 0)
    message(SEND_ERROR "FAIL [${case}]: the check rejected a valid graph:\n${all}")
  elseif(expect STREQUAL "FAIL")
    if(result EQUAL 0)
      message(SEND_ERROR "FAIL [${case}]: the check accepted a graph it must reject")
    elseif(NOT all MATCHES "${regex}")
      message(SEND_ERROR "FAIL [${case}]: the output does not match '${regex}':\n${all}")
    endif()
  endif()
  message(STATUS "${case}: configure exit ${result}")
endfunction()

run_case("valid graph through aliases" OK ""
  [=[
fixture_module(base lib "")
fixture_module(store domain store)
fixture_module(host domain host)
fixture_module(host_util domain host)
centurion_allow_domain_dependency(host store)
target_link_libraries(centurion_store INTERFACE centurion::base)
target_link_libraries(centurion_host_util INTERFACE centurion::host)
target_link_libraries(centurion_host INTERFACE centurion::store centurion::base)
]=])

run_case("undeclared domain edge through an alias" FAIL
  "centurion_host \\(domain\\) -> centurion_store \\(domain\\)"
  [=[
fixture_module(store domain store)
fixture_module(host domain host)
target_link_libraries(centurion_host INTERFACE centurion::store)
]=])

run_case("a domain edge declared in the other direction" FAIL
  "centurion_store \\(domain\\) -> centurion_host \\(domain\\)"
  [=[
fixture_module(store domain store)
fixture_module(host domain host)
centurion_allow_domain_dependency(host store)
target_link_libraries(centurion_store INTERFACE centurion::host)
]=])

run_case("lib that depends on a domain through an alias" FAIL
  "centurion_base \\(lib\\) -> centurion_store \\(domain\\)"
  [=[
fixture_module(base lib "")
fixture_module(store domain store)
target_link_libraries(centurion_base INTERFACE centurion::store)
]=])

run_case("cycle through aliases" FAIL "dependency cycle among: .*centurion_(left|right)"
  [=[
fixture_module(left domain shared)
fixture_module(right domain shared)
target_link_libraries(centurion_left INTERFACE centurion::right)
target_link_libraries(centurion_right INTERFACE centurion::left)
]=])

run_case("generator expression naming an alias" FAIL "Generator expressions on first-party targets"
  [=[
fixture_module(base lib "")
fixture_module(store domain store)
target_link_libraries(centurion_store INTERFACE "$<BUILD_INTERFACE:centurion::base>")
]=])

file(REMOVE_RECURSE "${WORK_DIR}")
