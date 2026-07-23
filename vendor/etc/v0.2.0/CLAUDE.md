# etc

Extension framework on top of the C++ STL — reusable C++23 modules shared
across projects. Module-only: `import std;` throughout, no headers.

- **Language:** C++23 with GNU extensions
- **Build:** CMake 4.3+ / Ninja / Clang 22+ (Homebrew LLVM, libc++)
- **Error model:** `std::expected<T, etc::basic_error<Code>>`; each domain owns
  a scoped `error_code` enum and aliases `using error = etc::basic_error<error_code>;`
- **Tests:** Catch2 v3 via CPM
- **Dependencies:** pinned release archives (`URL` + `URL_HASH SHA256`) via CPM
  into `vendor/` — never git trees

## Build

```sh
cmake --preset default                       # configure (Debug, Homebrew Clang, Ninja)
cmake --build build                          # build
ctest --test-dir build --output-on-failure   # run all tests
```

Sanitizer presets: `asan` (address+undefined) and `ubsan` (undefined only, an
isolated gate ASan can't mask) build into `build-asan/` / `build-ubsan/`;
run ctest against those directories. The `asan` preset also enables the
libFuzzer harness and runs it as a bounded, deterministic ctest gate
(`argpcli_fuzz_token`, ~3s); deepen it with `-DETC_FUZZ_RUNS=…`, or run the
binary directly with a larger `-runs`/`-max_total_time` and no `-seed` to
fuzz exploratively.

```sh
cmake/coverage.sh              # llvm-cov summary for src/
cmake/coverage.sh --uncovered  # every uncovered region
```

Read that report with the caveat documented at the top of the script: much of
this codebase is tested at compile time (consteval validation, `static_assert`
suites, compile-time help rendering, compile-fail fixtures), which runtime
coverage cannot observe. A low number is a question, not a defect count.

## Conventions

- snake_case for all identifiers; private/protected members prefixed with `_`
- LLVM base style, 2-space indent, 100-col limit — enforced by `.clang-format`
  and `.clang-tidy`
- Class member variables at the top of the class
- Doxygen comments on all exported module-interface declarations, updated with
  the code in the same change
- Module interface files use `.cppm`; implementation units use `.cpp`
  (`module etc.<name>;` without `export`) — third-party headers stay in `.cpp`
  implementation units so they never leak into a module interface
- All modules are named `etc.*`; all exports live under the `etc` namespace
  (sub-namespaces per package, e.g. `etc::config`)

## Adding a new sub-package

1. Create `src/<name>/` with module `.cppm` file(s).
2. Add `src/<name>/CMakeLists.txt`: guard with `if(NOT TARGET etc_<name>)`,
   `add_library(etc_<name>)` + `etc::<name>` alias, `target_sources` with
   `FILE_SET CXX_MODULES`, `target_compile_features(... PUBLIC cxx_std_23)`.
3. Add `add_subdirectory(<name>)` to `src/CMakeLists.txt`.
4. Create `tests/<name>/` with `test_*.cpp` files and a `CMakeLists.txt` that
   defines `etc_<name>_tests` (link `Catch2::Catch2WithMain` + `etc::<name>`,
   set `CXX_MODULE_STD ON`, call `catch_discover_tests`); add
   `add_subdirectory(<name>)` to `tests/CMakeLists.txt`. Compile-fail fixtures
   go in `tests/<name>/compile_fail/` and register through
   `cmake/RunBuildFail.cmake` / `cmake/RunCompileFail.cmake` (see
   `tests/argpcli/CMakeLists.txt`).
5. Third-party dependencies go in the top-level `CMakeLists.txt` as pinned
   release archives, linked `PRIVATE` unless they appear in an interface.

## Extraction policy

Modules land here from the projects that proved them (centurion, argpcli, …)
once a second consumer exists — this repo is the destination of extractions,
not the place to grow speculative APIs. Keep extracted modules
application-neutral: no project-specific paths, prefixes, defaults, or policy.

## Known failure modes

- **CMake UUID mismatch.** `CMAKE_EXPERIMENTAL_CXX_IMPORT_STD` is tied to the
  CMake minor release; on upgrade, add the new UUID to the version block in
  the top-level `CMakeLists.txt`. Symptom: `import std;` fails to resolve.
- **Stale module cache.** After interface changes Ninja may miss transitive
  deps. Fix: `rm -rf build/` and reconfigure.
