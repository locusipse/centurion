# ------------------------------------------------------------------------------
# centurion::model — provider-neutral model response and routing facts.
# ------------------------------------------------------------------------------
add_library(centurion_model STATIC)
add_library(centurion::model ALIAS centurion_model)

target_sources(
  centurion_model
  PRIVATE model.cpp openai_chat.cpp
  PUBLIC FILE_SET CXX_MODULES FILES model.cppm openai_chat.cppm)

set_target_properties(centurion_model PROPERTIES CXX_MODULE_STD ON)

target_link_libraries(
  centurion_model
  PUBLIC centurion::http
  PRIVATE centurion::options centurion::warnings simdjson::simdjson)
