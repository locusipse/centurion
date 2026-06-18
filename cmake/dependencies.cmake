# ------------------------------------------------------------------------------
# Third-party dependencies, managed by CPM.
#
# Policy for this project:
#   * Sources are fetched as *release archives* (URL + URL_HASH), never git
#     trees — pinned and integrity-checked.
#   * They are cached under vendor/ (CPM_SOURCE_CACHE, set in the top-level
#     CMakeLists.txt) and committed to the repo, so builds are hermetic and
#     don't hit the network once vendored.
#
# To add a dependency: add a CPMAddPackage(NAME ... URL ... URL_HASH ...) block,
# configure once to populate vendor/, then commit the new vendor/ tree.
#
# SYSTEM YES marks the headers as system includes so our strict warnings /
# -Werror never fire on third-party code. EXCLUDE_FROM_ALL YES keeps their
# install rules and optional targets out of our build.
# ------------------------------------------------------------------------------

# spdlog — fast C++ logging. https://github.com/gabime/spdlog
CPMAddPackage(
  NAME spdlog
  VERSION 1.17.0
  URL https://github.com/gabime/spdlog/archive/refs/tags/v1.17.0.tar.gz
  URL_HASH SHA256=d8862955c6d74e5846b3f580b1605d2428b11d97a410d86e2fb13e857cd3a744
  EXCLUDE_FROM_ALL YES
  SYSTEM YES
  OPTIONS
    "SPDLOG_BUILD_EXAMPLE OFF"
    "SPDLOG_BUILD_TESTS OFF"
    "SPDLOG_INSTALL OFF"
    "SPDLOG_BUILD_PIC ON")

# simdjson — SIMD-accelerated JSON parsing. https://github.com/simdjson/simdjson
CPMAddPackage(
  NAME simdjson
  VERSION 4.6.4
  URL https://github.com/simdjson/simdjson/archive/refs/tags/v4.6.4.tar.gz
  URL_HASH SHA256=b091107844fe928158c5c2265c20360fff312889ddf7ebc4528a0f0f8f2ff9cd
  EXCLUDE_FROM_ALL YES
  SYSTEM YES
  OPTIONS
    "SIMDJSON_DEVELOPER_MODE OFF"
    "BUILD_SHARED_LIBS OFF")
