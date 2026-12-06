# Locate LLVM for the compiler and formatting tools.

if(NOT CENTURION_LLVM_ROOT)
  if(DEFINED ENV{LLVM_ROOT})
    set(_hp_llvm_root "$ENV{LLVM_ROOT}")
  else()
    find_program(_hp_brew brew)
    if(_hp_brew)
      execute_process(
        COMMAND "${_hp_brew}" --prefix llvm
        OUTPUT_VARIABLE _hp_llvm_root
        OUTPUT_STRIP_TRAILING_WHITESPACE
        RESULT_VARIABLE _hp_brew_result
        ERROR_QUIET)
      if(NOT _hp_brew_result EQUAL 0 OR NOT EXISTS "${_hp_llvm_root}/bin/clang++")
        unset(_hp_llvm_root)
      endif()
    endif()
    if(NOT _hp_llvm_root)
      find_program(_hp_path_clangxx clang++ REQUIRED)
      file(REAL_PATH "${_hp_path_clangxx}" _hp_path_clangxx)
      cmake_path(GET _hp_path_clangxx PARENT_PATH _hp_bin)
      cmake_path(GET _hp_bin PARENT_PATH _hp_llvm_root)
    endif()
  endif()
  set(CENTURION_LLVM_ROOT "${_hp_llvm_root}" CACHE PATH "Root of the LLVM installation used for the build and lint tools")
endif()
