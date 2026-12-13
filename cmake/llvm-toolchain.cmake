# Selects one coherent LLVM installation: clang, libc++ (headers, library and
# module metadata), clang-format and clang-tidy all come from the same prefix.
#
# Resolution order for the installation root:
#   1. -DCENTURION_LLVM_ROOT=<prefix>
#   2. the LLVM_ROOT environment variable
#   3. `brew --prefix llvm` when Homebrew is present
#   4. the directory containing clang++ on PATH
# Configure fails rather than falling back to a different compiler.

set(CENTURION_LLVM_MIN_MAJOR 23)

# The toolchain file is re-read for every try_compile project; forward the
# selected root so those projects resolve the same installation.
list(APPEND CMAKE_TRY_COMPILE_PLATFORM_VARIABLES CENTURION_LLVM_ROOT)

include("${CMAKE_CURRENT_LIST_DIR}/llvm-root.cmake")

set(_hp_clangxx "${CENTURION_LLVM_ROOT}/bin/clang++")
set(_hp_clang "${CENTURION_LLVM_ROOT}/bin/clang")
if(NOT EXISTS "${_hp_clangxx}")
  message(FATAL_ERROR "No clang++ under CENTURION_LLVM_ROOT='${CENTURION_LLVM_ROOT}'. Set -DCENTURION_LLVM_ROOT to an LLVM ${CENTURION_LLVM_MIN_MAJOR}+ installation.")
endif()

set(CMAKE_C_COMPILER "${_hp_clang}")
set(CMAKE_CXX_COMPILER "${_hp_clangxx}")

# libc++ module metadata. Homebrew places it in lib/c++/, which clang's default
# search does not cover, so ask the compiler for both known layouts.
foreach(_hp_candidate IN ITEMS "c++/libc++.modules.json" "libc++.modules.json")
  execute_process(
    COMMAND "${_hp_clangxx}" -stdlib=libc++ "-print-file-name=${_hp_candidate}"
    OUTPUT_VARIABLE _hp_modules_json
    OUTPUT_STRIP_TRAILING_WHITESPACE)
  if(IS_ABSOLUTE "${_hp_modules_json}" AND EXISTS "${_hp_modules_json}")
    break()
  endif()
  unset(_hp_modules_json)
endforeach()
if(NOT _hp_modules_json)
  message(FATAL_ERROR "Cannot locate libc++.modules.json for ${_hp_clangxx}; `import std;` needs libc++ built with module support.")
endif()
file(REAL_PATH "${_hp_modules_json}" _hp_modules_json)
set(CMAKE_CXX_STDLIB_MODULES_JSON "${_hp_modules_json}")

# Link and run against the libc++ that matches the headers and std module,
# not whatever libc++ the platform ships (/usr/lib on macOS).
cmake_path(GET _hp_modules_json PARENT_PATH _hp_libcxx_dir)
# CMake builds the std module from libc++'s std.cppm, and also synthesizes its
# BMI with each consumer's flags; clang flags libc++'s own `export module std;`
# as a reserved name, which first-party -Werror would make fatal. Remove when
# CMake/clang stop diagnosing the standard library's own module.
set(CMAKE_CXX_FLAGS_INIT "-stdlib=libc++ -Wno-reserved-module-identifier")
# A distributed binary must not need this LLVM installed (the `dist` preset). On Linux it links libc++, libc++abi
# and libunwind statically. On macOS that's unsafe: CoreFoundation loads the system's libc++, and two copies of the
# runtime in one process free each other's objects (a dist build aborted in ~ios_base). There, the release build
# ships this LLVM's dylibs beside the binary instead.
#
# The archives go in the standard libraries, which CMake puts after the objects and libraries of every link line:
# GNU ld takes from an archive only what the inputs before it need, so in the linker flags (placed before the
# objects) they would add nothing. libunwind.a sits beside libc++.a or in lib/ (apt.llvm.org), or in lib/unwind/
# (Homebrew). With it, --unwindlib=none keeps clang from adding libgcc_s, so the process has one unwinder.
list(APPEND CMAKE_TRY_COMPILE_PLATFORM_VARIABLES CENTURION_STATIC_RUNTIME)
set(_hp_runtime_libs "")
if(CENTURION_STATIC_RUNTIME AND NOT CMAKE_HOST_SYSTEM_NAME STREQUAL "Darwin")
  set(_hp_link_flags "-stdlib=libc++ -nostdlib++")
  set(_hp_runtime_libs "${_hp_libcxx_dir}/libc++.a ${_hp_libcxx_dir}/libc++abi.a")
  foreach(_hp_unwind_dir IN ITEMS "${_hp_libcxx_dir}" "${CENTURION_LLVM_ROOT}/lib" "${CENTURION_LLVM_ROOT}/lib/unwind")
    if(EXISTS "${_hp_unwind_dir}/libunwind.a")
      string(APPEND _hp_link_flags " --unwindlib=none")
      string(APPEND _hp_runtime_libs " ${_hp_unwind_dir}/libunwind.a")
      break()
    endif()
  endforeach()
  set(_hp_runtime_libs "-Wl,--start-group ${_hp_runtime_libs} -Wl,--end-group")
else()
  set(_hp_link_flags "-stdlib=libc++ -L${_hp_libcxx_dir} -Wl,-rpath,${_hp_libcxx_dir}")
  if(EXISTS "${CENTURION_LLVM_ROOT}/lib/unwind")
    # Homebrew LLVM's libc++ expects its bundled libunwind.
    string(APPEND _hp_link_flags " -L${CENTURION_LLVM_ROOT}/lib/unwind -lunwind")
  endif()
endif()
set(CMAKE_EXE_LINKER_FLAGS_INIT "${_hp_link_flags}")
set(CMAKE_SHARED_LINKER_FLAGS_INIT "${_hp_link_flags}")
set(CMAKE_MODULE_LINKER_FLAGS_INIT "${_hp_link_flags}")
set(CMAKE_C_STANDARD_LIBRARIES_INIT "${_hp_runtime_libs}")
set(CMAKE_CXX_STANDARD_LIBRARIES_INIT "${_hp_runtime_libs}")
