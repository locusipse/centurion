#!/usr/bin/env bash
#
# Assert that the pinned Linux container toolchain (docker/centuriond.Dockerfile
# ARGs) matches the macOS host's installed Homebrew LLVM/CMake/Ninja versions
# (the `base` CMake preset in CMakePresets.json), so a version bump on either
# side is caught here instead of silently diverging. See
# docs/toolchain-parity.md for the full parity contract and drift policy.
#
# The Dockerfile's ARG block is the single source of truth for the pinned
# container versions; this script reads it rather than duplicating the
# numbers, so a Dockerfile edit alone is enough to change what "pinned" means
# here.
#
# Usage:
#   scripts/check-toolchain-parity.sh
#
# Exits non-zero (with a diagnostic per mismatch) if the host toolchain drifts
# from the versions pinned for the container. Run this after any Homebrew
# `brew upgrade llvm|cmake|ninja`, and as part of CI's toolchain-parity check.
#
set -euo pipefail

script_dir=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
repo_root=$(cd "$script_dir/.." && pwd)
dockerfile="$repo_root/docker/centuriond.Dockerfile"

if [[ ! -f "$dockerfile" ]]; then
  echo "error: $dockerfile not found" >&2
  exit 2
fi

extract_arg() {
  local name="$1"
  sed -nE "s/^ARG ${name}=(.*)$/\1/p" "$dockerfile" | head -n1
}

pinned_llvm_major=$(extract_arg LLVM_MAJOR)
pinned_cmake_version=$(extract_arg CMAKE_VERSION)
pinned_ninja_version=$(extract_arg NINJA_VERSION)

for name_value in "LLVM_MAJOR=$pinned_llvm_major" "CMAKE_VERSION=$pinned_cmake_version" "NINJA_VERSION=$pinned_ninja_version"; do
  if [[ "${name_value#*=}" == "" ]]; then
    echo "error: could not find ${name_value%%=*} ARG in $dockerfile" >&2
    exit 2
  fi
done

homebrew_llvm_prefix="/opt/homebrew/opt/llvm"

fail=0

check_contains() {
  local label="$1" expected_substring="$2" actual="$3"
  if [[ "$actual" != *"$expected_substring"* ]]; then
    echo "MISMATCH: $label — pinned '$expected_substring', host reports '$actual'" >&2
    fail=1
  else
    echo "OK: $label matches pin '$expected_substring' (host: $actual)"
  fi
}

if [[ ! -x "$homebrew_llvm_prefix/bin/clang++" ]]; then
  echo "error: $homebrew_llvm_prefix/bin/clang++ not found — is Homebrew llvm installed? (brew install llvm)" >&2
  exit 2
fi

host_clang_version_line=$("$homebrew_llvm_prefix/bin/clang++" --version | head -n1)
check_contains "clang major version" "clang version ${pinned_llvm_major}." "$host_clang_version_line"

if ! command -v cmake >/dev/null 2>&1; then
  echo "error: cmake not found on PATH" >&2
  exit 2
fi
host_cmake_version=$(cmake --version | head -n1 | awk '{print $3}')
check_contains "cmake version" "$pinned_cmake_version" "$host_cmake_version"

if ! command -v ninja >/dev/null 2>&1; then
  echo "error: ninja not found on PATH" >&2
  exit 2
fi
host_ninja_version=$(ninja --version)
check_contains "ninja version" "$pinned_ninja_version" "$host_ninja_version"

if [[ "$fail" -ne 0 ]]; then
  cat >&2 <<EOF

Toolchain parity check FAILED.

Either the host Homebrew toolchain moved (brew upgrade llvm|cmake|ninja) or
docker/centuriond.Dockerfile's pinned ARGs are stale. Update whichever side is
behind, refresh docs/toolchain-parity.md's version table, and re-run this
script until it passes.
EOF
  exit 1
fi

echo "Toolchain parity check passed: container pins (LLVM ${pinned_llvm_major}, CMake ${pinned_cmake_version}, Ninja ${pinned_ninja_version}) match the host toolchain."
