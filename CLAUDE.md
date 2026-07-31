# centurion

Workflow agent runner — the daemon (`centuriond`) plus a terminal CLI
(`centurion`). C++23, built with CMake. Reusable project modules live under
`src/lib/`, command applications under `src/cmd/`, and shared CMake machinery
under `cmake/`.

## Context routing table

Find the area you're touching and read that source of truth first; treat it as
authoritative for its column.

| If the work is about…                                      | Read first                                   |
|------------------------------------------------------------|----------------------------------------------|
| Product intent, goals, user journeys, success criteria      | [docs/product-spec.md](docs/product-spec.md) |
| Runtime architecture, component boundaries, invariants      | [docs/tech-spec.md](docs/tech-spec.md)       |
| Workflow replay engine (definitions, runs, evaluators, control) | [docs/workflow-engine.md](docs/workflow-engine.md) |
| Daemon internal layout — where components live, layering, invariants | [src/cmd/daemon/README.md](src/cmd/daemon/README.md) |
| Daemon transport — wire protocol, framing, auth, threading, streaming | [docs/transport.md](docs/transport.md)       |
| SQLite entities, columns, state machines, transaction rules | [docs/data-model.md](docs/data-model.md)     |
| Delivery sequence, current implementation status, exit gates| [docs/roadmap.md](docs/roadmap.md)           |
| Accepted design-gap worklist (GAP-001…019) and closure      | [docs/gap-analysis.md](docs/gap-analysis.md) |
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
- When implementation status changes materially, update the status paragraphs
  in `docs/roadmap.md` (and the register in `docs/gap-analysis.md` if a gap's
  closure criteria are affected) in the same commit.

## Architecture decision records (ADRs)

Significant architecture decisions are recorded as ADRs under **`docs/adr/`**,
following the conventions in [docs/adr/README.md](docs/adr/README.md):

- One decision per file, named `NNNN-short-slug.md` with a monotonically
  increasing number. Statuses: `proposed`, `accepted`, `superseded by NNNN`.
- **When an ADR is required:** anything that changes the durability/replay
  model, the SQLite schema's architectural invariants, the `centurion.v1` wire
  contract, the coroutine/executor/store concurrency topology, the Lua host
  surface or sandbox policy, security/authorization boundaries, or adds a
  dependency outside the established vendoring convention.
- Closing a P0 gap in `docs/gap-analysis.md` requires an accepted ADR; link it
  from the gap register.
- Accepted ADRs are immutable — write a new ADR that supersedes the old one
  rather than editing history.
- Keep the index in `docs/adr/README.md` current when adding an ADR.

## Documentation conventions

All prose-documentation rules live in
**[docs/documentation-guide.md](docs/documentation-guide.md)**. In brief:

- **Document what is true but not visible** — the *why*, the *boundary*, the
  *invariant*, the *reading order*. Mechanics belong in the code, not in prose.
- **Placement:** one directory's contract/orientation → a **README** in that
  directory (a map, not a manual); a cross-cutting contract or intent that spans
  directories → a **`docs/` spec**; a significant decision → an **ADR**;
  recoverable from the code → an in-code comment or nothing.
- **Specs use timeless present tense for the target** plus **one status matrix**
  (`Built` / `Partial` / `Planned` with a reference) near the top. No "currently
  we only…" hedging in the prose; whole-future subsections may tag the heading
  `[Planned]`.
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

Current set: **spdlog 1.17.0** (logging, consumed only via `etc::log`),
**simdjson 4.6.4** (JSON, consumed only via `etc::json`),
**SQLite 3.53.3** (durable store), **Catch2 3.15.0** (testing), **Abseil
20250512.1** (Protocol Buffers support), **Protocol Buffers 35.1** (service
contracts and C++ generation), **gRPC 1.82.1** (daemon RPC transport per
ADR-0032/0027; reuses the vendored Abseil and Protobuf and vendors its own
c-ares, re2, zlib, and BoringSSL at gRPC 1.82.1's tested commits), **Botan
3.12.0** (cryptographic primitives,
consumed only via `centurion::crypto`; minimized amalgamation generated at
configure time by upstream `configure.py` — see ADR-0024), **uuidv7-h
0.1.6** (UUIDv7 generation, also wrapped by `centurion::crypto`), and
**etc 0.2.0** (foundation modules `etc.error`, `etc.log`, `etc.config`,
`etc.json`, `etc.argpcli` — private repo, vendored per ADR-0028; upgrades
need `GITHUB_TOKEN=$(gh auth token)`).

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

Presets (`cmake --list-presets`):

| Preset    | Build type     | Notes                                |
|-----------|----------------|--------------------------------------|
| `debug`   | Debug          | warnings-as-errors                   |
| `asan`    | Debug          | + Address / UB sanitizers            |
| `tsan`    | Debug          | + Thread sanitizer (excludes ASan)   |
| `release` | RelWithDebInfo | optimized                            |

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
