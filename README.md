# centurion
Workflow agent runner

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
