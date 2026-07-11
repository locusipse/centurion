# centurion
Workflow agent runner

Centurion is the daemon that runs workflow agents, plus a terminal CLI, built
around a core engine library shared by both.

## Layout

| Path           | What                                                               |
|----------------|--------------------------------------------------------------------|
| `src/activity/` | `centurion::activity` — registry and durable coroutine workers    |
| `src/async/`   | `centurion::async` — coroutine tasks, executors, structured scopes |
| `src/engine/`  | `centurion::engine` — core engine module                            |
| `src/store/`   | `centurion::store` — durable SQLite state                           |
| `src/service/` | Embedded Protobuf application services                              |
| `src/daemon/`  | `centuriond` — the daemon                                          |
| `src/cli/`     | `centurion` — the terminal client                                  |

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

## Development services

The development stack runs
[CLIProxyAPI](https://github.com/router-for-me/CLIProxyAPI) as the OpenAI-compatible
provider for `centuriond`:

```sh
docker compose up -d
docker compose logs -f centurion-cli-proxy-api
```

The API is available to the host-built daemon at `http://127.0.0.1:18317/v1`;
this host port is distinct from Pensum's CLIProxyAPI development port, `8317`.
Use the development API key `centurion-dev`. The daemon does not consume this
endpoint yet; these are the values to use when its provider configuration is
added. A container added to this Compose project can instead use
`http://centurion-cli-proxy-api:8317/v1`.

Authenticate the proxy with whichever upstream provider is needed. For Codex:

```sh
docker compose exec centurion-cli-proxy-api \
  /CLIProxyAPI/CLIProxyAPI -no-browser --codex-login
```

The command prints a URL to finish the OAuth flow. Claude and Antigravity use
the same command with `--claude-login` and `--antigravity-login`, respectively.
Credentials and logs live in named Docker volumes, so they survive stopping the
stack with `docker compose down` and never enter the repository. To also delete
that local state, run `docker compose down -v`.

The image defaults to the pinned `v7.2.65` release. Override the image or host
port when needed:

```sh
CLIPROXYAPI_IMAGE=eceasy/cli-proxy-api:latest \
CLIPROXYAPI_PORT=28317 docker compose up -d
```

## Design documents

The planned durable Lua workflow and agent harness is described in:

- [Product specification](docs/product-spec.md)
- [Technical specification](docs/tech-spec.md)
- [SQLite data model](docs/data-model.md)
- [Implementation roadmap](docs/roadmap.md)
- [Design gap analysis](docs/gap-analysis.md)

The current embedded application boundary accepts the generated `centurion.v1`
Protobuf run messages directly. It supports idempotent run creation, durable run
lookup, and cursor-based replay of committed events without serialization or a
socket transport.

## Dependencies

Third-party libraries are vendored under `vendor/` as pinned, integrity-checked
release archives and managed by [CPM](https://github.com/cpm-cmake/CPM.cmake).
They are committed to the repo, so builds are hermetic — no network access is
needed once vendored.

| Library                                                | Version    | Purpose          |
|--------------------------------------------------------|------------|------------------|
| [spdlog](https://github.com/gabime/spdlog)             | 1.17.0     | Logging          |
| [simdjson](https://github.com/simdjson/simdjson)       | 4.6.4      | JSON parsing     |
| [SQLite](https://sqlite.org)                           | 3.53.3     | Durable store    |
| [Catch2](https://github.com/catchorg/Catch2)           | 3.15.0     | Testing          |
| [Abseil](https://github.com/abseil/abseil-cpp)         | 20250512.1 | Protobuf support |
| [Protocol Buffers](https://github.com/protocolbuffers/protobuf) | 35.1 | Service contracts |

Declarations live in [`cmake/dependencies.cmake`](cmake/dependencies.cmake). To
add one, append a `CPMAddPackage(NAME ... URL ... URL_HASH SHA256=...)` block,
configure once to populate `vendor/`, then commit the new `vendor/` subtree.

## Tests

After configuring and building a preset, run its tests with:

```sh
ctest --preset debug
```

Catch2 cases are discovered individually by CTest. The store suite exercises
reversible migrations, idempotency, checksum validation, sequence and pair
validation, atomic run/event commits, optimistic concurrency, legal workflow
state transitions, activity leases and generation fencing, effect-aware lease
recovery, durable retry restoration, cancellation fencing, and close/reopen
recovery. Service tests exercise embedded Protobuf idempotency and cursor replay
for workflow and activity events. Coroutine tests verify deferred resumption,
typed child results, cancellation propagation, observed exceptions, and frame
lifetime under structured ownership. Timer cases use deterministic monotonic
time to cover elapsed deadlines, cancellation races, and scope destruction.
Activity-worker cases exercise registry ownership, lease heartbeats, fenced
success, durable transient retry, unregistered-type failure, and shutdown into
lease recovery. Supervisor cases cover bounded admission, retry-to-success
polling, expired-lease startup recovery, and graceful drain.
