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
#
# M2 appends the minimal runtime stage on top of `build` (per
# ADR-0003 and artifact 468 "Runtime stage"), e.g.:
#   FROM debian:trixie-slim@<digest> AS runtime
#   COPY --from=build /src/build/linux-container/bin/centuriond /usr/local/bin/centuriond
#   # + the matching libc++ shared runtime packages (see docs/toolchain-parity.md
#   #   "What the runtime stage needs").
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
# Pins, in order: the base image (by digest), LLVM/clang/libc++ (by exact
# apt.llvm.org package version, matching the Homebrew clang the host build
# pins — see docs/toolchain-parity.md), CMake, and Ninja (both by exact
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

# LLVM clang + libc++, pinned to an exact apt.llvm.org snapshot for
# llvm-toolchain-trixie-${LLVM_MAJOR} (not the rolling "llvm-toolchain-trixie"
# alias, which tracks Debian's own default and would drift). binutils
# (ar/ranlib, needed by this project's static libraries) and libc6-dev (libc
# headers/crt objects) are not present in the `slim` base image.
RUN apt-get update -qq \
    && apt-get install -y -qq --no-install-recommends \
         ca-certificates curl gnupg \
    && curl -fsSL https://apt.llvm.org/llvm-snapshot.gpg.key \
         -o /etc/apt/trusted.gpg.d/apt.llvm.org.asc \
    && echo "deb http://apt.llvm.org/trixie/ llvm-toolchain-trixie-${LLVM_MAJOR} main" \
         > /etc/apt/sources.list.d/llvm.list \
    && apt-get update -qq \
    && apt-get install -y -qq --no-install-recommends \
         binutils \
         libc6-dev \
         "clang-${LLVM_MAJOR}" \
         "libc++-${LLVM_MAJOR}-dev" \
         "libc++abi-${LLVM_MAJOR}-dev" \
         "libunwind-${LLVM_MAJOR}-dev" \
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

# centuriond lands at build/linux-container/bin/centuriond (the shared
# CMAKE_RUNTIME_OUTPUT_DIRECTORY set in the top-level CMakeLists.txt). M2's
# runtime stage copies it, and the matching libc++ shared runtime, from here.
