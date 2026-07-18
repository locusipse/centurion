# ------------------------------------------------------------------------------
# centurion::log — logging facade (formatted info/warn/error records) over the
# vendored spdlog. Consumers depend only on this module so the backing logging
# library remains swappable; no other target may include spdlog directly.
# ------------------------------------------------------------------------------
add_library(centurion_log STATIC)
add_library(centurion::log ALIAS centurion_log)

target_sources(centurion_log PUBLIC FILE_SET CXX_MODULES FILES log.cppm)
target_sources(centurion_log PRIVATE log.cpp)

set_target_properties(centurion_log PROPERTIES CXX_MODULE_STD ON)

target_link_libraries(
  centurion_log
  PRIVATE centurion::options centurion::warnings spdlog::spdlog)
