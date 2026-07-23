# etc

Extension framework on top of the C++ STL — a library of reusable modules
shared across projects. 100% module-driven: C++23 modules with `import std;`
throughout, no headers.

Modules are extracted here from the projects that proved them, once a second
consumer exists. The current set came out of
[centurion](https://github.com/locumipsum/centurion).

## Modules

```
src/
  error/    # basic_error<Code>: classified error carrier with source location (module: etc.error)
  config/   # Compile-time config schema + tiered loader: defaults < file < env < invocation (module: etc.config)
  argpcli/  # Compile-time, allocation-free CLI parsing, dispatch, help, completion (module: etc.argpcli)
  log/      # Format-string logging over spdlog with a test-observable sink (module: etc.log)
  json/     # simdjson dom facade + strict JSON writer (module: etc.json)
```

Each module directory has its own README with examples and the full surface.
Modules are independent unless noted — mix and match:

- **`etc.error`** — `basic_error<Code>`, a shared carrier for one domain's
  classified errors. Each consumer keeps its own scoped `error_code` enum and
  aliases `using error = etc::basic_error<error_code>;`; the carrier adds an
  owned diagnostic message and the `std::source_location` of the failure.
  No dependencies; everything else's error model builds on it.
- **`etc.config`** — a `constexpr` schema of typed, validated configuration
  entries (`schema` / `entry` / `fixed_string`), plus a tiered loader:
  `builder` applies overrides from JSON files, environment variables, and
  caller-parsed invocation values (later sources win), then freezes into an
  immutable `view` with compile-time-checked typed access
  (`view.get<"daemon.port">()`) and per-key provenance. Uses `etc.error` and
  `etc.json`.
- **`etc.argpcli`** — the whole CLI declared as one `constexpr` value and
  validated at compile time (invalid trees don't build); allocation-free
  parsing with GNU-style option/positional permutation, declarative
  environment-variable fallback, list-splitting delimiters, and integer range
  constraints, a fixed-size handler dispatch table, help pages rendered at
  compile time, and constexpr completion queries. No dependencies.
- **`etc.log`** — `std::format`-checked logging over a pinned spdlog, with a
  `set_sink` observer so tests assert on records instead of scraping stderr.
  No `etc` dependencies; wraps spdlog privately.
- **`etc.json`** — simdjson's dom API behind a module facade (`document` /
  `value` / `object` / `array`, RFC 6901 pointers, typed `get<T>`), plus a
  writer with RFC 8259 escaping, non-finite-double rejection, sticky misuse
  errors, and parsed-subtree re-emission (`writer::value(json::value)` /
  `minify`). Uses `etc.error`; wraps simdjson privately.

## Requirements

- CMake 4.3+ (the `import std;` opt-in UUID is tied to the CMake minor release)
- Clang 22+ (Homebrew LLVM) with libc++
- Ninja (required for C++23 module dependency scanning)

## Building

```sh
cmake --preset default                       # configure (Debug)
cmake --build build                          # build
ctest --test-dir build --output-on-failure   # test
```

Sanitizer gates build into their own directories (`build-asan/`,
`build-ubsan/`) so they never disturb the default build:

```sh
cmake --preset asan  && cmake --build --preset asan  && ctest --test-dir build-asan  --output-on-failure
cmake --preset ubsan && cmake --build --preset ubsan && ctest --test-dir build-ubsan --output-on-failure
```

`asan` runs the combined `address,undefined` set; `ubsan` narrows to
`undefined` alone so UB is exercised as an isolated gate no ASan interception
can mask. Both instrument the vendored dependencies too
(`ETC_ENABLE_SANITIZERS` / `ETC_SANITIZER_SET` for custom sets).

Dependencies (simdjson, spdlog, Catch2) are pinned release archives (URL +
SHA256) fetched via [CPM](https://github.com/cpm-cmake/CPM.cmake) into
`vendor/`.

## Consuming

The top-level `CMakeLists.txt` detects subdirectory consumption: a parent
project that vendors this repo (e.g. via `CPMAddPackage` with a release
archive) gets only the library targets (`etc::error`, `etc::config`,
`etc::argpcli`, `etc::log`, `etc::json`) and is expected to provide the
toolchain, the `import std;` opt-in, and the third-party dependencies the
enabled modules need (simdjson for `etc::json`/`etc::config`, spdlog for
`etc::log`; `etc::error` and `etc::argpcli` need none).

## Conventions

- snake_case everywhere; private members prefixed with `_`
- LLVM base style, 2-space indent, 100-col limit (`.clang-format`, `.clang-tidy`)
- All modules named `etc.*`; all exports under the `etc` namespace
- `std::expected<T, etc::basic_error<Code>>` for error propagation
- Doxygen comments on module interfaces
