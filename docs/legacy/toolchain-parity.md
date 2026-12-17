# Container ↔ Host Toolchain Parity

> Archived: this document describes the retired product (tag `legacy/daemon-final`); it is kept for history and is not current. See [the legacy README](README.md).

## Status

Accepted for M1 of ADR-0003
(containerized dev-stack topology). Covers the `toolchain` stage of
[`docker/centuriond.Dockerfile`](https://github.com/locusipse/centurion/blob/legacy/daemon-final/docker/centuriond.Dockerfile) and the
`linux-container` CMake preset in
[`CMakePresets.json`](https://github.com/locusipse/centurion/blob/legacy/daemon-final/CMakePresets.json). The M2 runtime stage (the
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
| Clang/LLVM | `/opt/homebrew/opt/llvm` — Homebrew formula `llvm` | apt.llvm.org `llvm-toolchain-trixie-22` (pinned codename+major, not the rolling `llvm-toolchain-trixie` alias) | **Major**: both use LLVM 22; package patch revisions may move independently |
| CMake | Homebrew formula `cmake`                          | Kitware official release tarball, `cmake-${CMAKE_VERSION}-linux-{x86_64,aarch64}.tar.gz`, SHA-256 verified | **Exact**: both `4.4.0` as of this writing |
| Ninja | Homebrew formula `ninja`                          | Upstream GitHub release binary (`ninja-linux[-aarch64].zip`), SHA-256 verified | **Exact**: both `1.13.2` as of this writing |
| Base OS | macOS (host)                                      | `debian:trixie-slim`, pinned by image digest in the Dockerfile's `DEBIAN_DIGEST` ARG | N/A — different OS by design; see ADR-0003 |

CMake and Ninja come from exact, integrity-checked release artifacts. LLVM is
pinned to apt.llvm.org's Debian-codename-and-major repository, which prevents a
major-version jump but can receive newer LLVM 22 package revisions; the host
parity assertion therefore checks the LLVM major only. The container's pins
live in the `ARG` block at the top of `docker/centuriond.Dockerfile`
(`LLVM_MAJOR`, `CMAKE_VERSION`, `NINJA_VERSION`); that block is the single
source of truth this document and `scripts/check-toolchain-parity.sh` both read
from.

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
`src/cmd/daemon/CMakeLists.txt` and CLAUDE.md) — this is source-level and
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

When the host LLVM major moves (a Homebrew formula bump), or the container's
CMake/Ninja pins or Debian base need to move, keep the declared parity level
re-synchronized rather than letting one side silently drift:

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

The path-scoped `container-amd64.yml` workflow builds the Dockerfile's
`runtime` and non-shipping `release-gate` targets for `linux/amd64`. This
exercises the amd64 CMake/Ninja download branches and SHA-256 pins, the offline
daemon/CLI/test configure and build, CTest, isolated installed CLI and
migration smoke, and runtime assembly before that architecture is relied on by
a consumer. The `linux-container-test` build preset caps Ninja at two jobs so
the full static test matrix and its largest links stay within the 8 GiB
Docker/CI worker memory boundary. Native CMake install places the reversible
SQL set at `${CMAKE_INSTALL_DATADIR}/centurion/migrations`; the isolated prefix
therefore uses `/opt/centurion-smoke/share/centurion/migrations`. The release gate rejects
any set other than the exact 23 up/down pairs, runs the installed daemon only
against that directory, and requires `_sqlx_migrations` to contain ordered
versions 1 through 23 with `success = 1` and no failure rows.
`scripts/check-linux-container-release.sh` verifies the workflow keeps those
gates wired. Its BuildKit cache is shared under an amd64-specific scope to keep
repeat CI cost bounded without mixing architecture-specific layers.

## Host CLI delivery boundary

The `cli-build` and `cli-artifact` stages compile and export `centurion` only
for Linux hosts. `scripts/install-container-cli.sh` gates on `uname -s` before
invoking the opt-in `linux-cli` Compose profile, maps the artifact directory,
and runs the exporter as the invoking uid/gid so it cannot leave a root-owned
or unreadable binary. The wrapper canonicalizes the output to an absolute path
(resolving an override relative to the caller's working directory) and anchors
Compose to the repository root. The bundle includes the matching
libc++/libc++abi shared runtime beside an origin-relative ELF runpath. The
daemon-only `build` and `runtime` stages are unchanged.

macOS never consumes that Linux binary. It builds `centurion-cli` natively with
the existing Homebrew LLVM/libc++ `debug` (or `release`) preset. The negative
gate is asserted by `scripts/check-linux-cli-platform-gate.sh`.

The installed distribution applies the same boundary automatically. On Linux,
`scripts/install.sh` builds the `cli-artifact` target with a
`$ORIGIN/../lib` runpath, resolves exported SONAME links into immutable regular
files, and executes the CLI from its final `bin/` plus sibling `lib/` layout
before publishing a release. On macOS, it builds the native release-preset CLI
and never installs the Linux artifact. The resulting host-specific release is
selected under `~/.centurion/current` and exposed through the stable
`~/.centurion/bin` path; the shared installed Compose topology still runs the
locally built daemon image by its recorded content ID. ADR-0008's unified root
does not widen the daemon bind: only `config` and `token` enter the daemon
container, never CLIProxyAPI provider state.

## Runtime identity boundary

Accepted ADR-0006 makes `scripts/compose.sh` the supported daemon-stack
launcher. Native Linux maps the invoking non-root UID/GID so a daemon-created
owner-only token remains readable by the host CLI. Docker Desktop for Mac uses
the image's fixed unprivileged identity because macOS account IDs are not Linux
VM filesystem ownership. In both cases a bounded root entrypoint initializes
the daemon-owned database volume and, in development directory-bind mode,
narrowly repairs one safe legacy root-owned token. Installed file-bind mode
instead verifies the image-local configuration parent and the two individual
mounts, changes ownership of only that parent inode, and never changes either
mounted file. The entrypoint then irreversibly drops privileges before
executing the daemon or its healthcheck; no configuration bind is recursively
re-owned.

The launcher also resolves the public endpoint precedence (default
`47932` < `~/.centurion/config` < `CENTURION_PORT`) with a real JSON decoder
before Compose interpolation. That result is the host-loopback publication;
ADR-0004 keeps the daemon listener, healthcheck, and Docker target fixed at
`47932` inside the container namespace. Python 3 is required by this bounded
launcher step, and invalid or duplicate port values fail before Docker runs.

## What the runtime stage needs (M2 — done)

The M2 runtime stage (`docker/centuriond.Dockerfile`'s `runtime` stage) has
landed and consumed this handoff:

- The `centuriond` binary lands at `build/linux-container/bin/centuriond`
  inside the `build` stage (`COPY --from=build
  /src/build/linux-container/bin/centuriond ...`).
- It is dynamically linked against `libc++.so.1`/`libc++abi.so.1` resolved
  from the LLVM 22 packages selected by the major-qualified apt.llvm.org
  repository (package revisions may advance; see `ldd` output during this
  stage's validation). The runtime stage carries a matching libc++ runtime by
  copying the resolved `.so` files from the `build` stage (glob-matched under
  `/usr/lib/*-linux-gnu/`, landed in the runtime image's own
  `TARGETARCH`-mapped multiarch directory) rather than apt-installing
  `libc++1`/`libc++abi1` independently — one source of truth for the LLVM 22
  pin. `libgcc-s1`/`libc6` (the binary's other two shared deps per `ldd`) are
  already present in `debian:trixie-slim`.
- ABI compatibility across the different base image was verified with `ldd`
  inside the runtime image (no missing shared objects) and a `centuriond`
  process boot under `docker compose up` (see the `daemon-container-boot`
  gate evidence).
- `centuriond` reads migrations from a filesystem directory because
  `store::migrator::load` validates the paired `.sql` files at startup. Host
  and test builds retain `${PROJECT_SOURCE_DIR}/migrations` as their default;
  the runtime image copies the files to
  `/usr/share/centuriond/migrations` and selects that relocatable packaging
  path with `--migrations`. No `/src` build-workspace tree is shipped.
- The `runtime-missing-libcxx` negative fixture intentionally omits the copied
  libc++ runtime. CI runs it and requires a non-zero dynamic-loader failure
  that names `libc++.so.1`, keeping missing-runtime failures observable and
  diagnosable.
