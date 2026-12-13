# Script-mode (cmake -P) test of cmake/llvm-toolchain.cmake's link flags, run with a fake LLVM installation so it
# needs no Linux machine. GNU ld resolves archives in command-line order, so on Linux the static C++ runtime must come
# after the objects (the standard libraries), not in the linker flags CMake places before them; apt.llvm.org's LLVM
# keeps libunwind.a beside libc++.a and in <root>/lib, not in <root>/lib/unwind. The macOS flags must stay as they are.
#
# Usage: cmake -DWORK_DIR=<scratch directory> -P scripts/test-llvm-toolchain.cmake
cmake_minimum_required(VERSION 3.28)

if(NOT WORK_DIR)
  message(FATAL_ERROR "usage: cmake -DWORK_DIR=<dir> -P test-llvm-toolchain.cmake")
endif()
set(_toolchain "${CMAKE_CURRENT_LIST_DIR}/../cmake/llvm-toolchain.cmake")

# A fake LLVM root: clang++ answers -print-file-name for libc++.modules.json from a separate libc++ directory, as
# Ubuntu's packages do (/usr/lib/<triple>/), and libunwind.a is where `unwind_dir` says.
function(make_fake_llvm root unwind_dir)
  file(REMOVE_RECURSE "${root}")
  set(libcxx "${root}/triple")
  file(MAKE_DIRECTORY "${root}/bin" "${root}/lib" "${libcxx}")
  foreach(name libc++.modules.json libc++.a libc++abi.a)
    file(WRITE "${libcxx}/${name}" "")
  endforeach()
  if(unwind_dir)
    file(MAKE_DIRECTORY "${root}/${unwind_dir}")
    file(WRITE "${root}/${unwind_dir}/libunwind.a" "")
  endif()
  set(script "#!/bin/sh\nfor a in \"$@\"; do\n  case $a in\n")
  string(APPEND script "  -print-file-name=libc++.modules.json) echo '${libcxx}/libc++.modules.json'; exit 0 ;;\n")
  string(APPEND script "  -print-file-name=*) echo \"\${a#-print-file-name=}\"; exit 0 ;;\n  esac\ndone\n")
  file(WRITE "${root}/bin/clang++" "${script}")
  file(CHMOD "${root}/bin/clang++" PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE)
  file(WRITE "${root}/bin/clang" "")
endfunction()

# Each failed expectation is reported and fails the script at its end (SEND_ERROR keeps it going).
function(expect_match name regex)
  if(NOT "${${name}}" MATCHES "${regex}")
    message(SEND_ERROR "FAIL [${case}]: ${name}='${${name}}' does not match '${regex}'")
  endif()
endfunction()
function(expect_no_match name regex)
  if("${${name}}" MATCHES "${regex}")
    message(SEND_ERROR "FAIL [${case}]: ${name}='${${name}}' matches '${regex}'")
  endif()
endfunction()
function(expect_equal name expected)
  if(NOT "${${name}}" STREQUAL "${expected}")
    message(SEND_ERROR "FAIL [${case}]: ${name}='${${name}}', expected '${expected}'")
  endif()
endfunction()

# Evaluates the toolchain file as `host` would, with the static runtime on or off; results land in the caller's scope
# as exe_flags and cxx_libs.
function(evaluate root host static)
  set(CENTURION_LLVM_ROOT "${root}")
  set(CMAKE_HOST_SYSTEM_NAME "${host}")
  set(CENTURION_STATIC_RUNTIME ${static})
  include("${_toolchain}")
  file(REAL_PATH "${root}" real_root)
  string(REPLACE "${real_root}" "<root>" exe_flags "${CMAKE_EXE_LINKER_FLAGS_INIT}")
  string(REPLACE "${real_root}" "<root>" cxx_libs "${CMAKE_CXX_STANDARD_LIBRARIES_INIT}")
  set(exe_flags "${exe_flags}" PARENT_SCOPE)
  set(cxx_libs "${cxx_libs}" PARENT_SCOPE)
  message(STATUS "${host} static=${static}: flags='${exe_flags}' libs='${cxx_libs}'")
endfunction()

foreach(layout IN ITEMS "triple" "lib" "lib/unwind")
  set(case "linux static, libunwind.a in ${layout}")
  string(REPLACE "/" "-" leaf "${layout}")
  set(root "${WORK_DIR}/fake-${leaf}")
  make_fake_llvm("${root}" "${layout}")
  evaluate("${root}" Linux ON)
  expect_no_match(exe_flags "\\.a( |$)")
  expect_match(exe_flags "-nostdlib\\+\\+")
  expect_match(exe_flags "--unwindlib=none")
  expect_match(cxx_libs "<root>/triple/libc\\+\\+\\.a .*<root>/triple/libc\\+\\+abi\\.a")
  expect_match(cxx_libs "<root>/${layout}/libunwind\\.a")
endforeach()

set(case "linux static, no libunwind.a")
make_fake_llvm("${WORK_DIR}/fake-none" "")
evaluate("${WORK_DIR}/fake-none" Linux ON)
expect_match(cxx_libs "libc\\+\\+abi\\.a")
expect_no_match(cxx_libs "libunwind")
expect_no_match(exe_flags "unwindlib")

# macOS and non-static builds keep the shared libc++ of this LLVM, with no standard libraries added.
set(case "darwin static")
make_fake_llvm("${WORK_DIR}/fake-darwin" "lib/unwind")
evaluate("${WORK_DIR}/fake-darwin" Darwin ON)
expect_equal(exe_flags "-stdlib=libc++ -L<root>/triple -Wl,-rpath,<root>/triple -L<root>/lib/unwind -lunwind")
expect_equal(cxx_libs "")

set(case "linux shared")
evaluate("${WORK_DIR}/fake-darwin" Linux OFF)
expect_equal(exe_flags "-stdlib=libc++ -L<root>/triple -Wl,-rpath,<root>/triple -L<root>/lib/unwind -lunwind")
expect_equal(cxx_libs "")

file(REMOVE_RECURSE "${WORK_DIR}")
