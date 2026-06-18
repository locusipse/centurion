# centurion

Workflow agent runner — the daemon (`centuriond`) plus a terminal CLI
(`centurion`). C++23, built with CMake. Sources live in `src/daemon` and
`src/cli`; shared CMake machinery lives in `cmake/`.

## C++ conventions

- **C++23 and beyond, always.** This is a modern C++ codebase — target C++23
  features freely and prefer modern idioms (ranges, `std::expected`, concepts,
  `constexpr`, RAII, value semantics, `auto`-returning trailing syntax) over
  legacy patterns. No C++17-or-earlier-era workarounds when a current language
  feature does the job.
- **Modules first.** Author new code as C++ modules (`.cppm` / `export module`),
  not translation-unit-plus-header pairs. Reach for a module before reaching for
  a header.
- **Avoid header files.** Do not create `.h`/`.hpp` headers for our own code as
  the default — interfaces belong in module interface units. If a header is
  genuinely unavoidable (a toolchain/library gap with no module-based path),
  that's acceptable, but treat it as the exception and prefer `.hpp` for our own
  headers. Reserve `.h` for C headers and third-party libraries.

## Third-party dependency convention

This project vendors its dependencies. Follow this convention exactly — do not
introduce `find_package`, git submodules, or `FetchContent` for application
dependencies.

- **Manager:** [CPM](https://github.com/cpm-cmake/CPM.cmake). `cmake/CPM.cmake`
  is checked in; the top-level `CMakeLists.txt` (and `scripts/get_cpm.sh`)
  bootstrap the latest release if it's missing.
- **Source form:** release **archives only** (`URL` + `URL_HASH SHA256=...`).
  Never git trees/tags — no `GIT_REPOSITORY`, no submodules. Pinned and
  integrity-checked.
- **Location:** everything is cached under `vendor/` (via `CPM_SOURCE_CACHE`,
  set in the top-level `CMakeLists.txt`) and **committed**. Builds are hermetic:
  once a dep is vendored, configuring touches no network.
- **Declarations:** all `CPMAddPackage(...)` calls live in
  `cmake/dependencies.cmake` — one home for every third-party library. Use
  `SYSTEM YES` (keeps our strict warnings / `-Werror` off their headers) and
  `EXCLUDE_FROM_ALL YES`.

### Adding or upgrading a dependency

1. Add/edit a `CPMAddPackage(NAME ... VERSION ... URL ... URL_HASH SHA256=...)`
   block in `cmake/dependencies.cmake`.
2. Configure once (e.g. `cmake --preset debug`) to download and extract it into
   `vendor/`.
3. Link it onto the relevant target(s) in `src/*/CMakeLists.txt`.
4. **Commit the new/updated `vendor/` subtree** along with the CMake change.
5. Keep the version in sync across the three places it appears: the
   `CPMAddPackage` call, the comment in the top-level `CMakeLists.txt`, and the
   table in `README.md`.

Current set: **spdlog 1.17.0** (logging), **simdjson 4.6.4** (JSON).

## Build

```sh
cmake --preset debug      # or: release, asan
cmake --build --preset debug
```

Out-of-source only (in-source builds are blocked); artifacts land in
`build/<preset>/bin`. Presets pin Homebrew clang + libc++, use the Ninja
generator, and require CMake 4.3.

### Modules / `import std;` toolchain notes

Building this project needs a specific toolchain — it is not portable to
arbitrary compilers, by design:

- **Ninja** is required (the presets set it). C++ module dependency scanning
  does not work with the Makefiles generator.
- **Homebrew LLVM clang + its libc++** (`/opt/homebrew/opt/llvm`). The macOS SDK
  libc++ ships no `std` module, so the presets force Homebrew's libc++ via
  `-stdlib=libc++ -nostdinc++ -isystem .../include/c++/v1` and link/rpath against
  `.../lib/c++`.
- `import std;` is experimental in CMake: gated by
  `CMAKE_EXPERIMENTAL_CXX_IMPORT_STD` (a per-release UUID, set before
  `project()`) and opted in per target with the `CXX_MODULE_STD` property.
- The std module manifest is pre-seeded in the preset
  (`CMAKE_CXX_STDLIB_MODULES_JSON`) because CMake's auto-probe
  (`clang -print-file-name=libc++.modules.json`) can't find it under Homebrew's
  `lib/c++` layout. If you upgrade LLVM and the path changes, update that preset
  variable (and the experimental UUID if you also upgrade CMake).
