# centurion

Agent-facing harness substrate: the building blocks for constructing, running,
watching and evaluating agent loops. Loops are Lua workflows on
[centurion-engine](https://github.com/locumipsum/centurion-engine); model calls
and tools are native activities. Product shape: CI for agent loops. See
[docs/direction.md](docs/direction.md).

`main` still holds the previous product: a daemon (`centuriond`), a terminal
console CLI (`centurion`) and an embedded copy of the engine modules, until
Centurion consumes centurion-engine. C++23, built with CMake. Reusable project
modules live under `src/lib/`, command applications under `src/cmd/`, and shared
CMake machinery under `cmake/`.

## Context routing table

Find the area you're touching and read that source of truth first; treat it as
authoritative for its column.

| If the work is about…                                      | Read first                                   |
|------------------------------------------------------------|----------------------------------------------|
| Product direction, repository roles, substrate design decisions | [docs/direction.md](docs/direction.md) |
| Delivery order and status of the substrate slice            | [docs/substrate-roadmap.md](docs/substrate-roadmap.md) |
| Workflow engine — replay, runs, activities, extensions, bundles, Lua host surface | [centurion-engine](https://github.com/locumipsum/centurion-engine) (`docs/architecture.md`, `docs/adr/`, `docs/extraction-plan.md`) |
| Daemon internal layout — where components live, layering, invariants | [src/cmd/daemon/README.md](src/cmd/daemon/README.md) |
| Daemon transport — wire protocol, framing, auth, threading, streaming | [docs/transport.md](docs/transport.md)       |
| SQLite entities, columns, state machines, transaction rules | [docs/data-model.md](docs/data-model.md)     |
| Superseded (historical, not authoritative): old product and tech specs, roadmap, gap register, library consumption, in-repo engine spec | [product-spec](docs/product-spec.md), [tech-spec](docs/tech-spec.md), [roadmap](docs/roadmap.md), [gap-analysis](docs/gap-analysis.md), [library-consumption](docs/library-consumption.md), [consumer-integration](docs/consumer-integration.md), [workflow-engine](docs/workflow-engine.md) |
| Recorded architecture decisions                             | [docs/adr/](docs/adr/)                       |
| Documentation authoring — READMEs, specs, now-vs-future convention | [docs/documentation-guide.md](docs/documentation-guide.md) |
| C++ coding style, modules, naming, in-code Doxygen policy   | [docs/coding_style_guide.md](docs/coding_style_guide.md) |
| Migration authoring and runner rules                        | [migrations/README.md](migrations/README.md) |
| Wire contract (`centurion.v1` Protobuf)                     | [protos/README.md](protos/README.md) + `protos/centurion/v1/` |
| Dev model-provider stack (CLIProxyAPI)                      | `compose.yaml`, `dev/cliproxyapi/`, README   |
| Linux container toolchain, host/container version parity    | [docs/toolchain-parity.md](docs/toolchain-parity.md) + `docker/centuriond.Dockerfile` |

Routing rules:

- A change that alters an architectural contract (durability, replay, state
  machines, public API, wire compatibility, concurrency topology, security
  boundaries) needs an ADR first — see below.
- Schema changes update `docs/data-model.md` and add a reversible migration
  pair in the same change.
- When implementation status changes materially, update the step table in
  `docs/substrate-roadmap.md` (and the status matrix in `docs/direction.md`) in
  the same commit. The superseded `roadmap.md` and `gap-analysis.md` are not
  updated.

## Architecture decision records (ADRs)

Significant architecture decisions are recorded as ADRs under **`docs/adr/`**,
following the conventions in [docs/adr/README.md](docs/adr/README.md):

- One decision per file, named `NNNN-short-slug.md` with a monotonically
  increasing number. Statuses: `proposed`, `accepted`, `superseded by NNNN`.
- **When an ADR is required:** anything that changes Centurion's own contracts —
  activity contracts (model call, tools, sandbox), the content-block message
  format and provider adapters, the run-event stream, eval and trace records,
  Centurion's SQLite schema invariants, the `centurion.v1` wire contract,
  security/authorization boundaries, or a dependency outside the established
  vendoring convention.
- **Engine-surface changes** (durability/replay model, the Lua host surface or
  sandbox policy, scheduling, the engine schema) need an engine ADR in
  centurion-engine, not a Centurion ADR.
- Accepted ADRs are immutable — write a new ADR that supersedes the old one
  rather than editing history.
- Keep the index in `docs/adr/README.md` current when adding an ADR.

## Documentation conventions

All prose-documentation rules live in
**[docs/documentation-guide.md](docs/documentation-guide.md)** — read it before
authoring. Two rules apply to every change, including changes to this file:

- **Register every README and spec** in the routing table above (or from a parent
  doc) — an unlinked document dies unread.
- **One source of truth per fact** — link, never duplicate. Update docs in the
  same change as the contract/boundary/status/schema they describe.

## C++ conventions

All C++ style rules live in **[docs/coding_style_guide.md](docs/coding_style_guide.md)** —
language level (C++23+), modules-first / no headers, class member layout, the
underscore member-naming rules, and the Doxygen comment/documentation policy
(public API documented, comments updated with the code at generation time).
Follow it for all C++ in this repo.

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
- **Transitive-dependency exception:** a transitive dependency of a vendored
  library that publishes no tagged releases (e.g. BoringSSL) may be pinned by
  a commit- or date-based source archive plus `URL_HASH SHA256=...` instead;
  the bans on `GIT_REPOSITORY`/submodules/`FetchContent`/`find_package` still
  apply.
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
3. Link it onto the relevant target(s) in `src/{lib,cmd}/*/CMakeLists.txt`.
4. **Commit the new/updated `vendor/` subtree** along with the CMake change.
5. Keep the version in sync across the three places it appears: the
   `CPMAddPackage` call, the comment in the top-level `CMakeLists.txt`, and the
   table in `README.md`.

Consumption boundaries: spdlog only via `etc::log`; simdjson only via
`etc::json`; Botan and uuidv7-h only via `centurion::crypto` (Botan's minimized
amalgamation is generated at configure time by upstream `configure.py` — see
ADR-0024). `etc` is a private repo vendored per ADR-0028; upgrades need
`GITHUB_TOKEN=$(gh auth token)`. The full set and pinned versions live in
`cmake/dependencies.cmake`.

## Build

Building is two distinct steps — **configure** then **build** — and you must
configure before you can build:

```sh
cmake --preset debug          # configure: generates build/debug/ (run once)
cmake --build --preset debug  # build: re-run this on every code change
```

- **Configure** (`cmake --preset <name>`) runs the CMakeLists logic, resolves
  deps, and generates the build system. It creates `build/<preset>/` for you.
- **Build** (`cmake --build --preset <name>`) just drives Ninja in that already
  generated directory; it does *not* configure, so it errors with "not a
  directory" if you skip the configure step. Ninja auto-re-runs configure when
  it detects a `CMakeLists.txt`/preset edit, so for plain code changes you only
  need the build command.

Presets (`cmake --list-presets`): `debug`, `asan`, `tsan`, `release`, plus the
`linux-container*` set (see [docs/toolchain-parity.md](docs/toolchain-parity.md)).
Note `tsan` excludes ASan.

Each configures into its own `build/<preset>/` so they coexist. Binaries land
in `build/<preset>/bin/` (`centuriond`, `centurion`). To start clean, delete the
dir: `rm -rf build/debug` then reconfigure.

In-tree builds under `build/` are expected and git-ignored; in-source builds
(`cmake .` at the root) are rejected by a guard. A single command that chains
configure + build (`cmake --workflow`) is not set up yet. Presets pin Homebrew
clang + libc++, use the Ninja generator, and require CMake 4.3.

**Editor / clangd:** configuring symlinks `compile_commands.json` to the repo
root, where clangd/nvim discover it with no extra config. The link is recreated
each configure and points at the build you last configured, so keep a `debug`
build configured for tooling. (Both the link and the database are git-ignored.)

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
  `CMAKE_EXPERIMENTAL_CXX_IMPORT_STD` (a per-release UUID selected for supported
  CMake 4.3/4.4 versions before `project()`) and opted in per target with the
  `CXX_MODULE_STD` property.
- The std module manifest is pre-seeded in the preset
  (`CMAKE_CXX_STDLIB_MODULES_JSON`) because CMake's auto-probe
  (`clang -print-file-name=libc++.modules.json`) can't find it under Homebrew's
  `lib/c++` layout. If you upgrade LLVM and the path changes, update that preset
  variable (and the experimental UUID if you also upgrade CMake).
