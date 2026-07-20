if(NOT TARGET etc_argpcli)

add_library(etc_argpcli)
add_library(etc::argpcli ALIAS etc_argpcli)

target_sources(etc_argpcli
  PUBLIC
    FILE_SET CXX_MODULES FILES
      argpcli.cppm
      names.cppm
      declaration.cppm
      validation.cppm
      input.cppm
      parser.cppm
      option_grammar.cppm
      positional_grammar.cppm
      parse_errors.cppm
      parse_state.cppm
      conversion.cppm
      result.cppm
      actions.cppm
      dispatch.cppm
      help.cppm
      complete.cppm
      driver.cppm
)

target_compile_features(etc_argpcli PUBLIC cxx_std_23)
set_target_properties(etc_argpcli PROPERTIES CXX_MODULE_STD ON)

endif()
