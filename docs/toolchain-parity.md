# Container ↔ Host Toolchain Parity

## Status

Accepted for M1 of [ADR-0003](adr/0003-containerized-dev-stack-topology.md)
(containerized dev-stack topology). Covers the `toolchain` stage of
[`docker/centuriond.Dockerfile`](../docker/centuriond.Dockerfile) and the
`linux-container` CMake preset in
[`CMakePresets.json`](../CMakePresets.json). The M2 runtime stage (the
`runtime` stage of the same Dockerfile) has landed and consumed the handoff
this document left for it; see "What the runtime stage needs" below, now
marked done.

## Why this exists

The project pins its macOS host toolchain deliberately — Homebrew LLVM
clang + libc++, `import std;`, CMake ≥ 4.3, Ninja — because C++ module
dependency scanning and the experimental `import std;` support are sensitive
to exact compiler/CMake combinations (see CLAUDE.md "Modules / `import std;`
toolchain notes"). The Linux container build needs an *equivalent* toolchain,
not merely "some Clang." This document is the record of what "equivalent"
means today, how to verify it holds, and what to do when it stops holding.

## Pinned versions

| Component | Host (macOS, Homebrew)                         | Container (Linux, `docker/centuriond.Dockerfile`)                              | Parity |
|-----------|-------------------------------------------------|----------------------------------------------------------------------------------|--------|
| Clang/LLVM | `/opt/homebrew/opt/llvm` — Homebrew formula `llvm` | apt.llvm.org `llvm-toolchain-trixie-22` (pinned codename+major, not the rolling `llvm-toolchain-trixie` alias) | **Exact**: both resolve to `22.1.8` as of this writing |
| CMake | Homebrew formula `cmake`                          | Kitware official release tarball, `cmake-${CMAKE_VERSION}-linux-{x86_64,aarch64}.tar.gz`, SHA-256 verified | **Exact**: both `4.4.0` as of this writing |
| Ninja | Homebrew formula `ninja`                          | Upstream GitHub release binary (`ninja-linux[-aarch64].zip`), SHA-256 verified | **Exact**: both `1.13.2` as of this writing |
| Base OS | macOS (host)                                      | `debian:trixie-slim`, pinned by image digest in the Dockerfile's `DEBIAN_DIGEST` ARG | N/A — different OS by design; see ADR-0003 |

Both the host and the container acquire Clang/CMake/Ninja from pinned,
integrity-checked sources rather than a rolling "latest" channel — the same
spirit as the `vendor/` CPM convention in CLAUDE.md, extended to the
toolchain itself. The container's pins live in the `ARG` block at the top of
`docker/centuriond.Dockerfile` (`LLVM_MAJOR`, `CMAKE_VERSION`,
`NINJA_VERSION`); that block is the single source of truth this document and
`scripts/check-toolchain-parity.sh` both read from.

## Compiler invocation: where the flags differ, and why

Both platforms build with `-std=c++23` (via `CMAKE_CXX_STANDARD 23` /
`cxx_std_23`) and `-stdlib=libc++`. The macOS preset (`base` in
`CMakePresets.json`) additionally passes:

```
CMAKE_CXX_FLAGS:        -stdlib=libc++ -nostdinc++ -isystem /opt/homebrew/opt/llvm/include/c++/v1
CMAKE_EXE_LINKER_FLAGS: -stdlib=libc++ -L/opt/homebrew/opt/llvm/lib/c++ -Wl,-rpath,/opt/homebrew/opt/llvm/lib/c++
```

`-nostdinc++ -isystem ...` is required on macOS because the Xcode Command
Line Tools SDK ships its *own* libc++ headers; without forcing the Homebrew
LLVM include path first, the compiler can pick up the SDK's (mismatched)
libc++ instead of the pinned Homebrew one. Debian trixie's `slim` base image
ships no C++ standard library headers at all until `libc++-22-dev` is
installed, and apt.llvm.org's `clang-22` package is configured (via its
resource-dir layout, `/usr/lib/llvm-22/`) to find its own matching libc++
headers automatically under `-stdlib=libc++` — there is no second,
conflicting libc++ installation to disambiguate against. The
`linux-container` preset therefore only needs:

```
CMAKE_CXX_FLAGS:        -stdlib=libc++
CMAKE_EXE_LINKER_FLAGS: -stdlib=libc++
```

This was verified empirically (not assumed): a minimal `import std;`
CMake/Ninja project built and ran cleanly inside `debian:trixie-slim` with
just `-stdlib=libc++` and clang-22, with no `-nostdinc++`/`-isystem` needed.

## `import std;` handling

`import std;` support is gated the same way on both platforms — this is a
CMake-version property, not an OS property. The top-level `CMakeLists.txt`
sets `CMAKE_EXPERIMENTAL_CXX_IMPORT_STD` to a per-CMake-minor-release UUID
before `project()`:

| CMake minor | UUID |
|---|---|
| 4.3.x | `451f2fe2-a8a2-47c3-bc32-94786d8fc91b` |
| 4.4.x | `f35a9ac6-8463-4d38-8eec-5d6008153e7d` |

Both host and container currently run CMake 4.4.0, so both take the 4.4.x
branch — no divergent handling needed. If either side moves to CMake 4.5,
the branch table in `CMakeLists.txt` needs a new UUID entry (it already
`FATAL_ERROR`s on an unhandled CMake version rather than guessing).

`import std;` is opted in per-target via `CXX_MODULE_STD ON` (see
`src/daemon/CMakeLists.txt` and CLAUDE.md) — this is source-level and
platform-independent; nothing in the container build changes it.

## The std-module manifest path (`CMAKE_CXX_STDLIB_MODULES_JSON`)

CMake's experimental `import std;` support needs to know where libc++ placed
the prebuilt `std`/`std.compat` module manifest. This path is toolchain- and
packaging-layout-specific and is **not** portable between Homebrew and
Debian's package layout:

| Platform | `CMAKE_CXX_STDLIB_MODULES_JSON` |
|---|---|
| Host (Homebrew) | `/opt/homebrew/opt/llvm/lib/c++/libc++.modules.json` |
| Container (Debian, apt.llvm.org LLVM 22) | `/usr/lib/llvm-22/lib/libc++.modules.json` |

The Debian `libc++-22-dev` package also installs a target-triplet-qualified
copy (e.g. `/usr/lib/aarch64-linux-gnu/libc++.modules.json` on arm64,
`/usr/lib/x86_64-linux-gnu/libc++.modules.json` on amd64). The
`llvm-${LLVM_MAJOR}`-qualified path was chosen for the `linux-container`
preset because it is architecture-invariant, so the same preset value works
whether the image is built for `linux/amd64` or `linux/arm64` — the
Dockerfile does not need an arch-conditional branch for this one setting the
way it does for the CMake/Ninja download URLs.

**Do not** copy the Homebrew path verbatim into a Linux config, and do not
assume the Debian path is `/usr/lib/libc++.modules.json` — both were
confirmed by inspecting the installed package's file list
(`dpkg -L libc++-22-dev`) rather than assumed.

## Configure-time hermeticity

The container's `build` stage builds against the committed `vendor/` CPM
source cache (`CPM_SOURCE_CACHE`, set in the top-level `CMakeLists.txt`) with
`RUN --network=none` on both the configure and build layers — this is the
same guarantee the host build gets implicitly (CPM never needs the network
once `vendor/` is populated), made explicit and enforced in the container.
See `docker/centuriond.Dockerfile`'s `build` stage comments for the negative
case (a missing `vendor/` subtree fails at configure with a clear
missing-dependency error, not a silent network fallback — CPM performs no
`FetchContent`/`find_package` fallback of its own).

## Verifying parity

`scripts/check-toolchain-parity.sh` asserts that the pinned container
versions (read from `docker/centuriond.Dockerfile`'s `ARG` block, so there is
one source of truth, not two numbers to keep in sync by hand) match what is
actually installed on the host:

```sh
scripts/check-toolchain-parity.sh
```

Run this after any `brew upgrade llvm|cmake|ninja` and as part of CI's
toolchain-parity check, so a host/CI/container version drift (for example, an
LLVM bump that moves the libc++ modules-manifest layout, as it did between
LLVM's own module-support iterations) is caught here instead of silently
diverging into "works on my machine" builds.

## Drift policy

When the host toolchain moves (a Homebrew formula bump) or the container
toolchain needs to move (a new LLVM/CMake/Ninja release, a Debian point
release), keep both sides pinned and re-synchronized rather than letting one
drift ahead:

1. Update the moving side's pin: either `brew upgrade` (host) or the `ARG`
   block in `docker/centuriond.Dockerfile` plus the corresponding SHA-256
   pins for CMake/Ninja (container).
2. Run `scripts/check-toolchain-parity.sh`; it will fail loudly until both
   sides agree again.
3. Update the version table in this document.
4. Rebuild the `toolchain` image (`docker build --target toolchain ...`) and
   re-run the `build` stage to confirm the daemon still compiles clean under
   `CENTURION_WARNINGS_AS_ERRORS`.
5. If the libc++ modules-manifest path moved (check via
   `dpkg -L libc++-<N>-dev | grep modules.json` inside a scratch container),
   update `CMAKE_CXX_STDLIB_MODULES_JSON` in the `linux-container-base`
   preset in `CMakePresets.json`.

A version pin is allowed to lag briefly (e.g. apt.llvm.org publishing a new
major before Homebrew does), but the two must not silently diverge — this
document plus the check script are how that's caught rather than discovered
downstream as an unreproducible build.

## Shared reuse by CI

The `toolchain` stage is a standalone, cacheable build target
(`docker build --target toolchain ...`). CI is expected to build and reuse
this exact image rather than reproducing the toolchain acquisition steps
independently, so the parity this document describes is a property of one
image, not of two independently-maintained toolchain definitions (host
Homebrew formulae vs. a hypothetical separate CI script). Any CI-specific
toolchain work should extend `docker/centuriond.Dockerfile`'s `toolchain`
stage rather than fork it.

## What the runtime stage needs (M2 — done)

The M2 runtime stage (`docker/centuriond.Dockerfile`'s `runtime` stage) has
landed and consumed this handoff:

- The `centuriond` binary lands at `build/linux-container/bin/centuriond`
  inside the `build` stage (`COPY --from=build
  /src/build/linux-container/bin/centuriond ...`).
- It is dynamically linked against `libc++.so.1`/`libc++abi.so.1` resolved
  from the pinned LLVM 22 apt snapshot (see `ldd` output during this stage's
  validation). The runtime stage carries a matching libc++ runtime by copying
  the resolved `.so` files from the `build` stage (glob-matched under
  `/usr/lib/*-linux-gnu/`, landed in the runtime image's own
  `TARGETARCH`-mapped multiarch directory) rather than apt-installing
  `libc++1`/`libc++abi1` independently — one source of truth for the LLVM 22
  pin. `libgcc-s1`/`libc6` (the binary's other two shared deps per `ldd`) are
  already present in `debian:trixie-slim`.
- ABI compatibility across the different base image was verified with `ldd`
  inside the runtime image (no missing shared objects) and a `centuriond`
  process boot under `docker compose up` (see the `daemon-container-boot`
  gate evidence).
- One item the original handoff note didn't anticipate: `centuriond` reads
  its migrations from a **compile-time filesystem path**
  (`CENTURION_MIGRATIONS` = `${PROJECT_SOURCE_DIR}/migrations` =
  `/src/migrations` for the `linux-container` preset), not an embedded
  resource — `store::migrator::load` lists `.sql` files from that directory
  at startup. The runtime stage also copies `migrations/` from `build` to the
  same `/src/migrations` path so migration application works unmodified.
