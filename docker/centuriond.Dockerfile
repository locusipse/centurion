# syntax=docker/dockerfile:1.7
#
# centuriond — multi-stage Linux image.
#
# Stage "toolchain": reproduces, on Linux, the pinned language level the
#   macOS host build uses (LLVM clang + libc++, `import std;`, CMake, Ninja).
#   A real, shared workstream — CI reuses this image directly. See
#   docs/toolchain-parity.md for the exact version pins and drift policy.
# Stage "build": configures and builds `centuriond` against the committed
#   `vendor/` tree with no network access at configure/build time.
# Stage "runtime": minimal `debian-slim` image (per ADR-0003 and artifact 468
#   "Runtime stage") carrying only the built `centuriond` binary, the matching
#   libc++ shared runtime it links against, and the `migrations/` directory at
#   a conventional runtime data path. See docs/toolchain-parity.md
#   "What the runtime stage needs" for the handoff this stage consumes.
#
# Configuring is hermetic because vendor/ is committed: CPM_SOURCE_CACHE
# (set in the top-level CMakeLists.txt) resolves every dependency declared in
# cmake/dependencies.cmake from the vendored archives, so the configure/build
# RUN layer below runs with --network=none.

ARG DEBIAN_DIGEST=sha256:28de0877c2189802884ccd20f15ee41c203573bd87bb6b883f5f46362d24c5c2
ARG LLVM_MAJOR=22
ARG CMAKE_VERSION=4.4.0
ARG NINJA_VERSION=1.13.2

# ------------------------------------------------------------------------------
# Stage: toolchain
#
# Pins, in order: the base image (by digest), LLVM/clang/libc++ (by the
# apt.llvm.org Debian-codename-and-major repository, matching the Homebrew
# clang major — see docs/toolchain-parity.md), CMake, and Ninja (both by exact
# upstream release + SHA-256, matching the host's installed versions). Ninja
# is required (not Make) because C++ module dependency scanning needs it —
# see CLAUDE.md "Modules / `import std;` toolchain notes".
#
# Network access is fine in this stage (apt.llvm.org, the CMake/Ninja release
# artifacts); it is the `build` stage's configure/build layer that must be
# offline.
# ------------------------------------------------------------------------------
FROM debian:trixie-slim@${DEBIAN_DIGEST} AS toolchain
ARG LLVM_MAJOR
ARG CMAKE_VERSION
ARG NINJA_VERSION
ARG TARGETARCH

ENV DEBIAN_FRONTEND=noninteractive

# LLVM clang + libc++, pinned to apt.llvm.org's major-qualified repository for
# llvm-toolchain-trixie-${LLVM_MAJOR} (not the rolling "llvm-toolchain-trixie"
# alias, which tracks Debian's own default and would drift). binutils
# (ar/ranlib, needed by this project's static libraries) and libc6-dev (libc
# headers/crt objects) are not present in the `slim` base image.
RUN apt-get update -qq \
    && apt-get install -y -qq --no-install-recommends \
         ca-certificates curl gnupg \
         python3 \
    && curl -fsSL https://apt.llvm.org/llvm-snapshot.gpg.key \
         -o /etc/apt/trusted.gpg.d/apt.llvm.org.asc \
    && echo "deb http://apt.llvm.org/trixie/ llvm-toolchain-trixie-${LLVM_MAJOR} main" \
         > /etc/apt/sources.list.d/llvm.list \
    # Debian trixie's own updates now ship LLVM ${LLVM_MAJOR} too, versioned
    # above apt.llvm.org's, and resolving to it paired libc++-22-dev headers
    # with Debian's libc++1-19 runtime (Debian's libc++-22-dev declares that
    # dependency): protoc then failed to link on std::__1::__hash_memory.
    # Every package from apt.llvm.org wins outright.
    && printf 'Package: *\nPin: origin apt.llvm.org\nPin-Priority: 1001\n' > /etc/apt/preferences.d/apt-llvm-org \
    && apt-get update -qq \
    && apt-get install -y -qq --no-install-recommends \
         binutils \
         libc6-dev \
         "clang-${LLVM_MAJOR}" \
         "libc++-${LLVM_MAJOR}-dev" \
         "libc++abi-${LLVM_MAJOR}-dev" \
         "libunwind-${LLVM_MAJOR}-dev" \
    # Headers and runtime must be one build; a mismatch links at best by luck.
    && test "$(dpkg-query -W -f='${Version}' libc++1)" = \
            "$(dpkg-query -W -f='${Version}' "libc++-${LLVM_MAJOR}-dev")" \
    && rm -rf /var/lib/apt/lists/*

# CMake — official Kitware Linux release tarball, pinned by exact version and
# verified by SHA-256 (mirrors the vendoring convention in CLAUDE.md: pinned
# release archives, integrity-checked, never a rolling channel). Matches the
# host's installed CMake exactly; both satisfy the project's
# `cmake_minimum_required(VERSION 4.3)` floor and the 4.3.x/4.4.x
# CXX_IMPORT_STD UUID branch in the top-level CMakeLists.txt.
RUN set -eu; \
    case "${TARGETARCH}" in \
      amd64) cmake_arch=x86_64; cmake_sha=3864eb649b4466ae126a64bbde1657adad78efbbaa068bf38201de5cf1b5349f ;; \
      arm64) cmake_arch=aarch64; cmake_sha=e98bb53e0b00a8f672424517d34c05bb9b94fd1c888c89e0b81bc8df51d1a94b ;; \
      *) echo "unsupported TARGETARCH=${TARGETARCH}" >&2; exit 1 ;; \
    esac; \
    curl -fsSL -o /tmp/cmake.tar.gz \
      "https://github.com/Kitware/CMake/releases/download/v${CMAKE_VERSION}/cmake-${CMAKE_VERSION}-linux-${cmake_arch}.tar.gz"; \
    echo "${cmake_sha}  /tmp/cmake.tar.gz" | sha256sum -c -; \
    mkdir -p /opt/cmake; \
    tar -xzf /tmp/cmake.tar.gz -C /opt/cmake --strip-components=1; \
    rm /tmp/cmake.tar.gz; \
    ln -s /opt/cmake/bin/cmake /usr/local/bin/cmake; \
    ln -s /opt/cmake/bin/ctest /usr/local/bin/ctest; \
    ln -s /opt/cmake/bin/cpack /usr/local/bin/cpack

# Ninja — official upstream release binary, pinned and checksummed. Required
# for C++ module dependency scanning (the Makefiles generator does not
# support it); matches the host's installed Ninja exactly.
RUN set -eu; \
    apt-get update -qq \
      && apt-get install -y -qq --no-install-recommends unzip \
      && rm -rf /var/lib/apt/lists/*; \
    case "${TARGETARCH}" in \
      amd64) ninja_asset=ninja-linux.zip; ninja_sha=5749cbc4e668273514150a80e387a957f933c6ed3f5f11e03fb30955e2bbead6 ;; \
      arm64) ninja_asset=ninja-linux-aarch64.zip; ninja_sha=fd2cacc8050a7f12a16a2e48f9e06fca5c14fc4c2bee2babb67b58be17a607fc ;; \
      *) echo "unsupported TARGETARCH=${TARGETARCH}" >&2; exit 1 ;; \
    esac; \
    curl -fsSL -o /tmp/ninja.zip \
      "https://github.com/ninja-build/ninja/releases/download/v${NINJA_VERSION}/${ninja_asset}"; \
    echo "${ninja_sha}  /tmp/ninja.zip" | sha256sum -c -; \
    unzip -q /tmp/ninja.zip -d /usr/local/bin; \
    chmod +x /usr/local/bin/ninja; \
    rm /tmp/ninja.zip

ENV PATH="/opt/cmake/bin:${PATH}"

# ------------------------------------------------------------------------------
# Stage: build
#
# Configures and builds `centuriond` with the `linux-container` CMake preset
# (CMakePresets.json), which selects this stage's pinned clang/libc++ and
# excludes the CLI and test targets — out of scope for the daemon image.
#
# .dockerignore excludes build/, .git, and host tooling caches; vendor/ is
# included deliberately: it is the committed CPM source cache that makes the
# configure step hermetic. The configure+build RUN layer runs with
# --network=none: CPM_SOURCE_CACHE resolves every dependency declared in
# cmake/dependencies.cmake from the vendored archives copied in above, and no
# download is attempted. If a vendor/ subtree the build needs is missing,
# configure fails there with a missing-dependency error — CPM performs no
# FetchContent/find_package network fallback to paper over it.
# ------------------------------------------------------------------------------
FROM toolchain AS build

WORKDIR /src
COPY . .

RUN --network=none cmake --preset linux-container
RUN --network=none cmake --build --preset linux-container

# Build the host-facing CLI as a separate artifact. The daemon build above and
# its runtime image stay unchanged; this stage only exists for the opt-in Linux
# export profile in compose.yaml.
FROM toolchain AS cli-build
ARG CENTURION_CLI_RPATH

WORKDIR /src
COPY . .

RUN --network=none cmake --preset linux-container \
      -B build/linux-container-cli \
      -DCENTURION_BUILD_CLI=ON \
      -DCENTURION_BUILD_DAEMON=OFF \
      "-DCMAKE_EXE_LINKER_FLAGS=-stdlib=libc++ -Wl,-rpath,${CENTURION_CLI_RPATH:-\$ORIGIN/lib}"
RUN --network=none cmake --build build/linux-container-cli --target centurion-cli

# Full Linux parity gate. This stage is never shipped: it builds both command
# applications and every test under the pinned container toolchain, runs CTest,
# installs to an isolated prefix, verifies the exact reversible migration set,
# and runs only the installed daemon against only those installed migrations.
# The final SQLite assertion requires twenty-six ordered successful migration
# records. The set is pinned in four places on purpose -- the name list, the
# file count, this note, and the SQLite range -- so adding a migration cannot
# land without deliberately widening the gate. Update all four together.
# Keeping this in the production Dockerfile makes CI reuse the exact toolchain
# stage documented by the parity contract.
FROM toolchain AS release-gate

WORKDIR /src
COPY . .

RUN --network=none cmake --preset linux-container-test
RUN --network=none cmake --build --preset linux-container-test
RUN ctest --preset linux-container-test --output-on-failure
RUN cmake --install build/linux-container-test --prefix /opt/centurion-smoke
RUN set -eu; \
    test -x /opt/centurion-smoke/bin/centurion; \
    test -x /opt/centurion-smoke/bin/centuriond; \
    migration_dir=/opt/centurion-smoke/share/centurion/migrations; \
    test -d "$migration_dir"; \
    # The installed set must be exactly the source tree's migrations: every one
    # shipped, nothing extra. Derived rather than listed, so a new migration
    # needs no edit here (task 6928; this list had stalled at 0028 unnoticed).
    ( cd /src/migrations && find . -maxdepth 1 -type f -name '*.sql' -printf '%f\n' | sort ) \
      > /tmp/expected-migrations; \
    ( cd "$migration_dir" && find . -maxdepth 1 -type f -printf '%f\n' | sort ) \
      > /tmp/installed-migrations; \
    test -s /tmp/expected-migrations; \
    diff -u /tmp/expected-migrations /tmp/installed-migrations; \
    set +e; \
    /opt/centurion-smoke/bin/centurion --help >/tmp/centurion-cli-probe.out 2>&1; \
    cli_status=$?; \
    set -e; \
    test "$cli_status" = 0; \
    grep -F "workflow agent runner CLI" /tmp/centurion-cli-probe.out >/dev/null; \
    set +e; \
    /opt/centurion-smoke/bin/centurion >/tmp/centurion-cli-usage.out 2>&1; \
    usage_status=$?; \
    set -e; \
    test "$usage_status" = 2; \
    grep -F "usage: centurion run" /tmp/centurion-cli-usage.out >/dev/null; \
    /opt/centurion-smoke/bin/centuriond --database /tmp/centurion-smoke.db \
      --migrations "$migration_dir" --migrate-only; \
    test -s /tmp/centurion-smoke.db
RUN python3 - <<'PY'
import sqlite3

connection = sqlite3.connect("file:/tmp/centurion-smoke.db?mode=ro", uri=True)
rows = connection.execute(
    "SELECT version, success FROM _sqlx_migrations ORDER BY version"
).fetchall()
import pathlib

# Every source migration, applied and successful, in order. Derived from the
# source tree so a new migration needs no edit here (task 6928).
versions = sorted(
    int(path.name.split("_", 1)[0]) for path in pathlib.Path("/src/migrations").glob("*.up.sql")
)
if not versions:
    raise SystemExit("no source migrations found under /src/migrations")
expected = [(version, 1) for version in versions]
if rows != expected:
    raise SystemExit(f"unexpected installed migration history: {rows!r}")
failed = connection.execute(
    "SELECT count(*) FROM _sqlx_migrations WHERE success <> 1"
).fetchone()[0]
if failed != 0:
    raise SystemExit(f"installed migration history contains {failed} failures")
PY

# Export-only image. Compose runs it as the invoking Linux user's uid/gid, so
# the mapped artifact is executable and host-owned rather than a root output.
FROM debian:trixie-slim@${DEBIAN_DIGEST} AS cli-artifact

COPY --from=cli-build /src/build/linux-container-cli/bin/centurion /opt/centurion/centurion
COPY --from=cli-build \
     /usr/lib/*-linux-gnu/libc++.so.1 /usr/lib/*-linux-gnu/libc++.so.1.0 \
     /usr/lib/*-linux-gnu/libc++abi.so.1 /usr/lib/*-linux-gnu/libc++abi.so.1.0 \
     /opt/centurion/lib/

ENTRYPOINT ["/bin/sh", "-eu", "-c"]
CMD ["mkdir -p /output/lib; install -m 0755 /opt/centurion/centurion /output/centurion; cp -P /opt/centurion/lib/* /output/lib/"]

# centuriond lands at build/linux-container/bin/centuriond (the shared
# CMAKE_RUNTIME_OUTPUT_DIRECTORY set in the top-level CMakeLists.txt). The
# runtime stage below copies it, and the matching libc++ shared runtime, from
# here.

# ------------------------------------------------------------------------------
# Stage: runtime
#
# Minimal `debian-slim` image carrying only what `centuriond` needs to run:
#
#   - the binary itself;
#   - the matching libc++ shared runtime it links against. `libc++.so.1` /
#     `libc++abi.so.1` are copied as the resolved `.so` files from `build`
#     rather than apt-installed independently in this stage, so there is one
#     source of truth for the pinned LLVM ${LLVM_MAJOR} build (the `toolchain`
#     stage's `ARG` block) instead of re-deriving the pin a second way — see
#     docs/toolchain-parity.md "What the runtime stage needs". `libgcc-s1` and
#     `libc6` (the binary's other two non-libc++ shared deps per `ldd`) are
#     already present in `debian:trixie-slim`.
#   - the `migrations/` directory at `/usr/share/centuriond/migrations`.
#     The image selects it through the daemon's explicit `--migrations` flag;
#     the source-tree compile-time default remains available to host builds.
#
# `TARGETARCH` (amd64/arm64) is mapped to the Debian multiarch triplet the
# same way the toolchain stage's CMake/Ninja download logic does, because the
# libc++ `.so`s copied from `build` land under that stage's single
# (single-platform) `<arch>-linux-gnu` directory, matched by glob without
# needing to know the triplet at COPY time.
# ------------------------------------------------------------------------------
FROM debian:trixie-slim@${DEBIAN_DIGEST} AS runtime
ARG TARGETARCH

# Installed-bundle publication verifies this immutable image metadata before
# selecting a release.  The labels describe protocol support compiled into the
# daemon; runtime readiness (including model-provider availability) continues
# to come from HealthService.Check.
LABEL io.centurion.capability.console="1" \
      io.centurion.capability.console.command-catalog="9"

RUN apt-get update -qq \
    && apt-get install -y -qq --no-install-recommends util-linux \
    && rm -rf /var/lib/apt/lists/*

COPY --from=build \
     /usr/lib/*-linux-gnu/libc++.so.1 /usr/lib/*-linux-gnu/libc++.so.1.0 \
     /usr/lib/*-linux-gnu/libc++abi.so.1 /usr/lib/*-linux-gnu/libc++abi.so.1.0 \
     /tmp/libcxx-runtime/
RUN set -eu; \
    case "${TARGETARCH}" in \
      amd64) triplet=x86_64-linux-gnu ;; \
      arm64) triplet=aarch64-linux-gnu ;; \
      *) echo "unsupported TARGETARCH=${TARGETARCH}" >&2; exit 1 ;; \
    esac; \
    mkdir -p "/usr/lib/${triplet}"; \
    mv /tmp/libcxx-runtime/* "/usr/lib/${triplet}/"; \
    rmdir /tmp/libcxx-runtime; \
    ldconfig

COPY --from=build /src/build/linux-container/bin/centuriond /usr/local/bin/centuriond
COPY --from=build /src/migrations /usr/share/centuriond/migrations
COPY docker/centuriond-entrypoint.sh /usr/local/bin/centuriond-entrypoint

# The daemon-owned SQLite database lives in a Docker named volume mounted at
# this path by compose.yaml (ADR-0003: never bind-mounted to the host); this
# stage only ensures the mount point exists so a fresh named volume attaches
# cleanly. /home/centurion/.centurion/runtime is the stable ADR-0032
# service-plane runtime directory: the composed owner-only Unix gRPC listener
# binds its socket (centuriond-v1.sock) there, and compose.yaml mounts a second
# daemon-owned named volume at it for the same never-bind-mounted reason (a Unix
# socket does not survive the virtiofs boundary). centuriond-entrypoint takes
# exclusive ownership of both volume mount points before the daemon binds.
RUN mkdir -p /home/centurion/.centurion/runtime /var/lib/centuriond \
    && printf '%s\n' centurion-installed-file-bind-root-v1 \
       >/home/centurion/.centurion/.centurion-image-config-root-v1 \
    && chmod 0444 /home/centurion/.centurion/.centurion-image-config-root-v1 \
    && chmod 0700 /home/centurion/.centurion /home/centurion/.centurion/runtime /var/lib/centuriond \
    && chmod 0755 /usr/local/bin/centuriond-entrypoint

ENV HOME=/home/centurion
# The installed image is the containerised topology (tech spec D3, task
# 6604): it ships no vendor agent CLIs, so provider activities are neither
# advertised nor admitted, and a workflow requesting one fails as an authority
# violation rather than a missing executable.
ENV CENTURION_DEPLOYMENT=containerised

# Loopback TCP transport slice of centurion.v1 (ADR-0003/ADR-0004, tech-spec
# 468). The daemon binds 127.0.0.1 in this namespace by default, or every
# interface in this namespace when compose sets the container-only
# CENTURION_CONTAINER_BIND=1 opt-in (ADR-0004); this EXPOSE documents the
# fixed in-container target port from ADR-0004. The supported launcher may
# publish a different config-resolved host port to this target; EXPOSE remains
# image metadata. See compose.yaml's port/healthcheck comments.
EXPOSE 47932

ENTRYPOINT ["/usr/local/bin/centuriond-entrypoint"]
CMD ["--database", "/var/lib/centuriond/centurion.db", "--migrations", "/usr/share/centuriond/migrations"]

# Negative test fixture: deliberately omit libc++/libc++abi. Running this
# stage must fail in the dynamic loader with a diagnostic naming libc++.so.1.
FROM debian:trixie-slim@${DEBIAN_DIGEST} AS runtime-missing-libcxx
COPY --from=build /src/build/linux-container/bin/centuriond /usr/local/bin/centuriond
COPY --from=build /src/migrations /usr/share/centuriond/migrations
ENTRYPOINT ["/usr/local/bin/centuriond"]
CMD ["--database", "/tmp/centurion.db", "--migrations", "/usr/share/centuriond/migrations", "--migrate-only"]
