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
if(NOT TARGET spdlog::spdlog)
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
endif()

# simdjson — SIMD-accelerated JSON parsing. https://github.com/simdjson/simdjson
if(NOT TARGET simdjson::simdjson)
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
endif()

# SQLite — embedded durable state store. https://sqlite.org
CPMAddPackage(
  NAME sqlite
  VERSION 3.53.3
  URL https://sqlite.org/2026/sqlite-amalgamation-3530300.zip
  URL_HASH SHA256=646421e12aac110282ef8cc68f1a62d4bb15fc7b8f09da0b53e29ee690500431
  DOWNLOAD_ONLY YES
  EXCLUDE_FROM_ALL YES
  SYSTEM YES)

if(sqlite_ADDED)
  add_library(sqlite3 STATIC "${sqlite_SOURCE_DIR}/sqlite3.c")
  add_library(SQLite::SQLite3 ALIAS sqlite3)
  target_include_directories(sqlite3 SYSTEM PUBLIC "${sqlite_SOURCE_DIR}")
  target_compile_definitions(
    sqlite3
    PRIVATE SQLITE_THREADSAFE=1 SQLITE_DEFAULT_FOREIGN_KEYS=1 SQLITE_DQS=0
            SQLITE_OMIT_LOAD_EXTENSION=1 SQLITE_USE_URI=1)
endif()

# Lua — embedded deterministic workflow language. https://www.lua.org
CPMAddPackage(
  NAME lua
  VERSION 5.5.0
  URL https://www.lua.org/ftp/lua-5.5.0.tar.gz
  URL_HASH SHA256=57ccc32bbbd005cab75bcc52444052535af691789dba2b9016d5c50640d68b3d
  DOWNLOAD_ONLY YES
  EXCLUDE_FROM_ALL YES
  SYSTEM YES)

if(lua_ADDED)
  set(_lua_sources
      lapi.c
      lauxlib.c
      lbaselib.c
      lcode.c
      lcorolib.c
      lctype.c
      ldblib.c
      ldebug.c
      ldo.c
      ldump.c
      lfunc.c
      lgc.c
      linit.c
      liolib.c
      llex.c
      lmathlib.c
      lmem.c
      loadlib.c
      lobject.c
      lopcodes.c
      loslib.c
      lparser.c
      lstate.c
      lstring.c
      lstrlib.c
      ltable.c
      ltablib.c
      ltm.c
      lundump.c
      lutf8lib.c
      lvm.c
      lzio.c)
  list(TRANSFORM _lua_sources PREPEND "${lua_SOURCE_DIR}/src/")
  add_library(lua_static STATIC ${_lua_sources})
  add_library(Lua::Lua ALIAS lua_static)
  target_include_directories(lua_static SYSTEM PUBLIC "${lua_SOURCE_DIR}/src")
  target_link_libraries(lua_static PUBLIC ${CMAKE_DL_LIBS})
  if(UNIX)
    target_link_libraries(lua_static PUBLIC m)
  endif()
endif()

# libuv — cross-platform asynchronous event backend. https://libuv.org
CPMAddPackage(
  NAME libuv
  VERSION 1.52.1
  URL https://github.com/libuv/libuv/archive/refs/tags/v1.52.1.tar.gz
  URL_HASH SHA256=478baf2599bfbc882c355288c9cb6f92e0e7dda435fa04031fa5b607cf3f414c
  EXCLUDE_FROM_ALL YES
  SYSTEM YES
  OPTIONS
    "LIBUV_BUILD_SHARED OFF"
    "LIBUV_BUILD_TESTS OFF"
    "LIBUV_BUILD_BENCH OFF")

# libcurl — event-driven HTTP transport. https://curl.se/libcurl/
CPMAddPackage(
  NAME curl
  VERSION 8.21.0
  URL https://curl.se/download/curl-8.21.0.tar.xz
  URL_HASH SHA256=aa1b66a70eace83dc624508745646c08ae561de512ab403adffb93ac87fc72e6
  EXCLUDE_FROM_ALL YES
  SYSTEM YES
  OPTIONS
    "BUILD_CURL_EXE OFF"
    "BUILD_SHARED_LIBS OFF"
    "BUILD_STATIC_LIBS ON"
    "BUILD_TESTING OFF"
    "BUILD_EXAMPLES OFF"
    "CURL_DISABLE_INSTALL ON"
    "CURL_ENABLE_SSL OFF"
    "HTTP_ONLY ON"
    "CURL_DISABLE_COOKIES ON"
    "CURL_DISABLE_ALTSVC ON"
    "CURL_DISABLE_HSTS ON"
    "CURL_DISABLE_PROXY ON"
    "CURL_USE_LIBPSL OFF"
    "CURL_USE_LIBSSH2 OFF"
    "CURL_ZLIB OFF"
    "CURL_BROTLI OFF"
    "CURL_ZSTD OFF"
    "USE_LIBIDN2 OFF"
    "USE_NGHTTP2 OFF"
    "ENABLE_ARES OFF"
    "PICKY_COMPILER OFF")

# FTXUI is presentation-only.  Source consumers that disable the stock CLI do
# not configure it, so their target graph has no terminal dependency.
if(CENTURION_BUILD_CLI)
  CPMAddPackage(
    NAME ftxui
    VERSION 7.0.0
    URL https://github.com/ArthurSonzogni/FTXUI/archive/refs/tags/v7.0.0.tar.gz
    URL_HASH SHA256=14bef1f8caff548c49af8eeadfca21910d66e93e68237f0c3d20236b60c01e7e
    EXCLUDE_FROM_ALL YES
    SYSTEM YES
    OPTIONS
      "FTXUI_BUILD_DOCS OFF"
      "FTXUI_BUILD_EXAMPLES OFF"
      "FTXUI_BUILD_MODULES OFF"
      "FTXUI_BUILD_TESTS OFF"
      "FTXUI_BUILD_TESTS_FUZZER OFF"
      "FTXUI_ENABLE_INSTALL OFF")
endif()

if(BUILD_TESTING)
  # Catch2 — unit and integration test framework. https://github.com/catchorg/Catch2
  CPMAddPackage(
    NAME Catch2
    VERSION 3.15.0
    URL https://github.com/catchorg/Catch2/archive/refs/tags/v3.15.0.tar.gz
    URL_HASH SHA256=9650c55e497759cc39b977e45524bc8acb15256061c112080916ab6cb0b1ea66
    EXCLUDE_FROM_ALL YES
    SYSTEM YES
    OPTIONS
      "CATCH_BUILD_TESTING OFF"
      "CATCH_BUILD_EXAMPLES OFF"
      "CATCH_BUILD_EXTRA_TESTS OFF"
      "CATCH_BUILD_FUZZERS OFF"
      "CATCH_ENABLE_WERROR OFF"
      "CATCH_INSTALL_DOCS OFF"
      "CATCH_INSTALL_EXTRAS OFF")
endif()

# Botan — cryptographic primitives (SHA-256/384, system CSPRNG, base64,
# constant-time comparison) consumed exclusively through centurion::crypto.
# https://botan.randombit.net
#
# Botan has no CMake build; the pristine release archive is vendored
# (DOWNLOAD_ONLY, like sqlite/lua) and a *minimized amalgamation* — only the
# modules named below plus their dependencies — is generated at configure time
# by upstream's configure.py into the build tree, then compiled as a static
# library. Generation is per-target (hardware SHA-2 on arm64/x86_64), touches
# no network, and never writes into vendor/. Requires python3, which both the
# host toolchain and docker/centuriond.Dockerfile already provide (ADR-0024).
CPMAddPackage(
  NAME botan
  VERSION 3.12.0
  URL https://github.com/randombit/botan/archive/3.12.0.tar.gz
  URL_HASH SHA256=cf152f47723876a7b8544925fc37183089933b95b9b30f41e79ab2f263ab7995
  DOWNLOAD_ONLY YES
  EXCLUDE_FROM_ALL YES
  SYSTEM YES)

if(botan_ADDED)
  find_package(Python3 COMPONENTS Interpreter REQUIRED)

  set(_botan_modules "sha2_32,sha2_64,hex,base64,system_rng")
  if(CMAKE_SYSTEM_PROCESSOR MATCHES "arm64|aarch64")
    string(APPEND _botan_modules ",sha2_32_armv8,sha2_64_armv8")
  elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64")
    string(APPEND _botan_modules ",sha2_32_x86,sha2_64_x86")
  endif()

  set(_botan_work "${CMAKE_BINARY_DIR}/botan-amalgamation-3.12.0")
  set(_botan_stamp "${_botan_work}/modules.stamp")
  set(_botan_stamp_content "${_botan_modules}")
  set(_botan_regenerate YES)
  if(EXISTS "${_botan_stamp}" AND EXISTS "${_botan_work}/botan_all.cpp")
    file(READ "${_botan_stamp}" _botan_previous_stamp)
    if(_botan_previous_stamp STREQUAL _botan_stamp_content)
      set(_botan_regenerate NO)
    endif()
  endif()

  if(_botan_regenerate)
    file(MAKE_DIRECTORY "${_botan_work}")
    message(STATUS "Generating Botan amalgamation (modules: ${_botan_modules})")
    execute_process(
      COMMAND
        "${Python3_EXECUTABLE}" "${botan_SOURCE_DIR}/configure.py"
        --minimized-build "--enable-modules=${_botan_modules}" --amalgamation
        --without-documentation --build-targets=static --cc=clang
        "--cc-bin=${CMAKE_CXX_COMPILER}"
      WORKING_DIRECTORY "${_botan_work}"
      RESULT_VARIABLE _botan_configure_result
      OUTPUT_VARIABLE _botan_configure_output
      ERROR_VARIABLE _botan_configure_output)
    if(NOT _botan_configure_result EQUAL 0)
      message(FATAL_ERROR "Botan amalgamation generation failed:\n${_botan_configure_output}")
    endif()
    file(WRITE "${_botan_stamp}" "${_botan_stamp_content}")
  endif()

  add_library(botan STATIC "${_botan_work}/botan_all.cpp")
  add_library(Botan::Botan ALIAS botan)
  target_compile_features(botan PRIVATE cxx_std_20)
  target_include_directories(botan SYSTEM PUBLIC "${_botan_work}")
endif()

# uuidv7-h — single-header RFC 9562 UUIDv7 field/monotonicity primitive; the
# caller (centurion::crypto) supplies clock, CSPRNG bytes, and state.
# https://github.com/LiosK/uuidv7-h
CPMAddPackage(
  NAME uuidv7
  VERSION 0.1.6
  URL https://github.com/LiosK/uuidv7-h/archive/refs/tags/v0.1.6.tar.gz
  URL_HASH SHA256=c4daf5690b1959f2f6eb14c5514a979f455a9bf90fb849033ba44cbf8c2973d9
  DOWNLOAD_ONLY YES
  EXCLUDE_FROM_ALL YES
  SYSTEM YES)

if(uuidv7_ADDED)
  add_library(uuidv7 INTERFACE)
  add_library(Uuidv7::Uuidv7 ALIAS uuidv7)
  target_include_directories(uuidv7 SYSTEM INTERFACE "${uuidv7_SOURCE_DIR}")
endif()

# etc — locumipsum's C++23 modules-first STL extension framework. Supplies the
# foundation modules etc.error, etc.log, etc.config, etc.json, and etc.argpcli
# (ADR-0028). Consumed as a subdirectory: etc detects non-top-level use and
# adds only its library targets; this project supplies the toolchain, the
# `import std;` opt-in, and the shared spdlog/simdjson dependencies (same
# pinned versions on both sides), so this block must come after those two.
#
# The repository is private. Vendoring or upgrading needs an authorized token:
#   GITHUB_TOKEN=$(gh auth token) cmake --preset debug
# Ordinary configures read the committed vendor/etc tree and need no token.
# CUSTOM_CACHE_KEY pins the vendor path independently of the auth argument
# (CPM otherwise hashes all download args into the cache key, which would fork
# the path on token presence). https://github.com/locumipsum/etc
if(DEFINED ENV{GITHUB_TOKEN})
  set(_etc_download_auth HTTP_HEADER "Authorization: Bearer $ENV{GITHUB_TOKEN}")
else()
  set(_etc_download_auth "")
endif()

if(NOT TARGET etc::error)
  CPMAddPackage(
    NAME etc
    VERSION 0.2.0
    URL https://github.com/locumipsum/etc/archive/refs/tags/v0.2.0.tar.gz
    URL_HASH SHA256=844397f1ba03765e2910d582ba2f36b40dacd704b8f797a9b314f229e3078abf
    CUSTOM_CACHE_KEY v0.2.0
    ${_etc_download_auth}
    EXCLUDE_FROM_ALL YES
    SYSTEM YES)
endif()

# Abseil — support library required by Protocol Buffers.
# https://github.com/abseil/abseil-cpp
CPMAddPackage(
  NAME abseil
  VERSION 20250512.1
  URL https://github.com/abseil/abseil-cpp/releases/download/20250512.1/abseil-cpp-20250512.1.tar.gz
  URL_HASH SHA256=9b7a064305e9fd94d124ffa6cc358592eb42b5da588fb4e07d09254aa40086db
  EXCLUDE_FROM_ALL YES
  SYSTEM YES
  OPTIONS
    "ABSL_BUILD_TESTING OFF"
    "ABSL_ENABLE_INSTALL OFF"
    "ABSL_PROPAGATE_CXX_STD ON"
    "ABSL_USE_SYSTEM_INCLUDES ON")

# Protocol Buffers — versioned service contracts and C++ code generation.
# https://github.com/protocolbuffers/protobuf
CPMAddPackage(
  NAME protobuf
  VERSION 35.1
  URL https://github.com/protocolbuffers/protobuf/releases/download/v35.1/protobuf-35.1.tar.gz
  URL_HASH SHA256=f0b6838e7522a8da96126d487068c959bc624926368f3024ac8fd03abd0a1ac4
  EXCLUDE_FROM_ALL YES
  SYSTEM YES
  OPTIONS
    "protobuf_BUILD_TESTS OFF"
    "protobuf_BUILD_CONFORMANCE OFF"
    "protobuf_BUILD_EXAMPLES OFF"
    "protobuf_BUILD_SHARED_LIBS OFF"
    "protobuf_BUILD_PROTOBUF_BINARIES ON"
    "protobuf_BUILD_PROTOC_BINARIES ON"
    "protobuf_BUILD_LIBUPB ON"
    "protobuf_INSTALL OFF"
    "protobuf_LOCAL_DEPENDENCIES_ONLY ON"
    "protobuf_WITH_ZLIB OFF")

# ------------------------------------------------------------------------------
# gRPC — the daemon RPC transport (ADR-0032, superseding ADR-0027).
# https://github.com/grpc/grpc
#
# gRPC reuses the Abseil and Protobuf already vendored above — never a second
# copy — and pulls c-ares, re2, zlib, and a TLS stack (BoringSSL) of its own.
# The GitHub *source archive* carries none of gRPC's git submodules, so those
# four transitive libraries are vendored here as pinned CPM archives
# (DOWNLOAD_ONLY, extracted+committed under vendor/) at exactly the commits
# gRPC 1.82.1 is tested against (bazel/grpc_deps.bzl), then handed to gRPC's own
# CMake through its "module" providers and "*_ROOT_DIR" knobs. gRPC's remaining
# submodules are proto-only (googleapis, xds, envoy-api, protoc-gen-validate,
# cel-spec); gRPC's own download-archives step populates them under
# vendor/grpc. The committed vendor/grpc tree already carries that output, so
# ordinary configures read it and touch no network; only a clean re-vendor
# (an empty/missing vendor/grpc) makes that step perform a one-time fetch.
#
# Reuse wiring:
#   * Abseil   — gRPC's cmake/abseil-cpp.cmake short-circuits on the existing
#                absl::strings target, so it is reused with no provider work.
#   * Protobuf — gRPC_PROTOBUF_PROVIDER=package; find_package(Protobuf CONFIG)
#                resolves to the in-tree build via CPM's package redirect, and
#                the existing protobuf::libprotobuf/libprotoc/protoc targets are
#                linked directly. No second protoc or libprotobuf is built.
#   * zlib / c-ares / re2 / BoringSSL — gRPC_*_PROVIDER=module against the
#                vendored *_ROOT_DIR sources below (add_subdirectory, no
#                find_package, no system libraries).
#
# gRPC/proto generated headers cannot compile inside a C++ module unit on the
# pinned toolchain, so only non-module TUs may include them (ADR-0027).
CPMAddPackage(
  NAME grpc_zlib
  VERSION 1.3.0.1-f1f503d
  URL https://github.com/madler/zlib/archive/f1f503da85d52e56aae11557b4d79a42bcaa2b86.tar.gz
  URL_HASH SHA256=da8937719bb6e9600a671f320934c0db3b8020c9c30fecda60b5a5ebdc9a1ea0
  DOWNLOAD_ONLY YES
  EXCLUDE_FROM_ALL YES
  SYSTEM YES)

CPMAddPackage(
  NAME grpc_cares
  VERSION 1.34.5-d3a507e
  URL https://github.com/c-ares/c-ares/archive/d3a507e920e7af18a5efb7f9f1d8044ed4750013.tar.gz
  URL_HASH SHA256=cd1968cd09d384a5c553c82bf53ba458e47e9bfcdc253a3627f1b36ea6f814e2
  DOWNLOAD_ONLY YES
  EXCLUDE_FROM_ALL YES
  SYSTEM YES)

CPMAddPackage(
  NAME grpc_re2
  VERSION 2022-04-01
  URL https://github.com/google/re2/archive/2022-04-01.tar.gz
  URL_HASH SHA256=1ae8ccfdb1066a731bba6ee0881baad5efd2cd661acd9569b689f2586e1a50e9
  DOWNLOAD_ONLY YES
  EXCLUDE_FROM_ALL YES
  SYSTEM YES)

CPMAddPackage(
  NAME grpc_boringssl
  VERSION 0.0.0-2b44a37
  URL https://github.com/google/boringssl/archive/2b44a3701a4788e1ef866ddc7f143060a3d196c9.tar.gz
  URL_HASH SHA256=bacdc92ab6ee2e1b1047638ca0c830247bdf6f62be55081be0e319cfa3478719
  DOWNLOAD_ONLY YES
  EXCLUDE_FROM_ALL YES
  SYSTEM YES)

# Point gRPC's "module" providers at the vendored transitive sources (its own
# submodule directories in the source archive are empty). These are ordinary
# variables read by gRPC's cmake/{zlib,cares,re2,ssl}.cmake before it
# add_subdirectory()s each dependency.
set(ZLIB_ROOT_DIR "${grpc_zlib_SOURCE_DIR}")
set(CARES_ROOT_DIR "${grpc_cares_SOURCE_DIR}")
set(RE2_ROOT_DIR "${grpc_re2_SOURCE_DIR}")
set(BORINGSSL_ROOT_DIR "${grpc_boringssl_SOURCE_DIR}")

# re2's own CMakeLists.txt defaults RE2_BUILD_TESTING=ON, which — once gRPC's
# module provider add_subdirectory()s it below — registers ~20 of re2's own
# ctest targets (charclass_test, re2_test, ...). Those targets are
# EXCLUDE_FROM_ALL and never built, so an unfiltered `ctest` reports them all
# as phantom failures. Force the option off before re2 configures so it
# performs no enable_testing()/add_test() of its own.
set(RE2_BUILD_TESTING OFF CACHE BOOL "" FORCE)

# Likewise, zlib's own CMakeLists.txt defaults ZLIB_BUILD_EXAMPLES=ON, which
# registers its own `example` ctest target (also EXCLUDE_FROM_ALL and never
# built) once gRPC's module provider add_subdirectory()s it below. Force it
# off for the same reason as RE2_BUILD_TESTING above.
set(ZLIB_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)

CPMAddPackage(
  NAME grpc
  VERSION 1.82.1
  URL https://github.com/grpc/grpc/archive/refs/tags/v1.82.1.tar.gz
  URL_HASH SHA256=d74186d8fa221cc7f07ec2db970098302559f73612f6cf340cfe754848c4fc29
  EXCLUDE_FROM_ALL YES
  SYSTEM YES
  OPTIONS
    "gRPC_BUILD_TESTS OFF"
    "gRPC_INSTALL OFF"
    "gRPC_BUILD_CODEGEN ON"
    "gRPC_BUILD_GRPC_CPP_PLUGIN ON"
    "gRPC_BUILD_GRPC_CSHARP_PLUGIN OFF"
    "gRPC_BUILD_GRPC_NODE_PLUGIN OFF"
    "gRPC_BUILD_GRPC_OBJECTIVE_C_PLUGIN OFF"
    "gRPC_BUILD_GRPC_PHP_PLUGIN OFF"
    "gRPC_BUILD_GRPC_PYTHON_PLUGIN OFF"
    "gRPC_BUILD_GRPC_RUBY_PLUGIN OFF"
    "gRPC_ABSL_PROVIDER package"
    "gRPC_PROTOBUF_PROVIDER package"
    "gRPC_ZLIB_PROVIDER module"
    "gRPC_CARES_PROVIDER module"
    "gRPC_RE2_PROVIDER module"
    "gRPC_SSL_PROVIDER module")

# BoringSSL enables -Wframe-larger-than=25344 together with -Werror on its
# crypto target. ASan legitimately expands the DES helper frames past that
# upstream threshold, so disable only that diagnostic for BoringSSL under a
# sanitizer build. Centurion's warning policy and sanitizer instrumentation
# remain in force for every project-owned target.
if(DEFINED centurion_sanitize_flags AND TARGET crypto AND
   CMAKE_CXX_COMPILER_ID MATCHES "^(Clang|AppleClang|GNU)$")
  target_compile_options(crypto PRIVATE -Wno-frame-larger-than)
endif()
