# centurion
Workflow agent runner

Centurion is the daemon that runs workflow agents, plus a terminal CLI, built
around a core engine library shared by both.

## Layout

| Path          | What                                                            |
|---------------|-----------------------------------------------------------------|
| `src/engine/` | `centurion::engine` — core engine, a pure C++ module (static lib) |
| `src/daemon/` | `centuriond` — the daemon                                       |
| `src/cli/`    | `centurion` — the terminal client                              |

## Build

Modern C++23, built with CMake (4.3+) and Ninja using Homebrew LLVM clang +
libc++. Configure, then build, via presets:

```sh
cmake --preset debug          # or: release, asan
cmake --build --preset debug
```

Binaries land in `build/<preset>/bin/` (`centuriond`, `centurion`); the engine
static lib in `build/<preset>/lib/`. Builds are out-of-source (in-source `cmake .`
is rejected). See [CLAUDE.md](CLAUDE.md) for the full toolchain notes — modules /
`import std;`, why the toolchain is pinned, and editor/clangd setup.

## Dependencies

Third-party libraries are vendored under `vendor/` as pinned, integrity-checked
release archives and managed by [CPM](https://github.com/cpm-cmake/CPM.cmake).
They are committed to the repo, so builds are hermetic — no network access is
needed once vendored.

| Library                                              | Version | Purpose       |
|------------------------------------------------------|---------|---------------|
| [spdlog](https://github.com/gabime/spdlog)           | 1.17.0  | Logging       |
| [simdjson](https://github.com/simdjson/simdjson)     | 4.6.4   | JSON parsing  |

Declarations live in [`cmake/dependencies.cmake`](cmake/dependencies.cmake). To
add one, append a `CPMAddPackage(NAME ... URL ... URL_HASH SHA256=...)` block,
configure once to populate `vendor/`, then commit the new `vendor/` subtree.
