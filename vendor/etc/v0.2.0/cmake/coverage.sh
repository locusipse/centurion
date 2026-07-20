#!/usr/bin/env bash
# Source-based coverage report for the etc test suites.
#
# Configures and runs the `coverage` preset, merges the per-test raw profiles,
# and prints a per-file region/line summary for src/ only (vendored code and the
# tests themselves are excluded — the question is which library code the suite
# reaches, not how much of Catch2 it runs).
#
#   cmake/coverage.sh                 # summary table
#   cmake/coverage.sh --uncovered     # plus every uncovered region, file by file
#
# Requires the Homebrew LLVM toolchain that the presets already pin.
#
# ---------------------------------------------------------------------------
# HOW TO READ THESE NUMBERS — they systematically understate this codebase.
#
# llvm-cov instruments RUNTIME execution. Large parts of this repo are tested
# at COMPILE time and are invisible to it, so a low percentage is usually a
# measurement artifact rather than a gap. Three sources of that:
#
#   1. `consteval` / `constexpr` code. `etc.argpcli`'s validation predicates,
#      the name grammar, and the compile-time-rendered help pages execute
#      during compilation. `validation.cppm` reports ~0% and `help.cppm` ~2%
#      while being exhaustively checked by `static_assert` and the 26
#      compile-fail fixtures, which no runtime profile can observe.
#   2. `static_assert`-style suites. tests/argpcli/test_complete.cpp is 41
#      static_asserts to 1 TEST_CASE, so the completion engine's value/provider
#      switch shows as unexecuted despite being fully asserted.
#   3. Template instantiation. Everything keyed on the declaration tree is
#      instantiated per fixture, and a region covered in one instantiation but
#      not another still counts against the file.
#
# The metric IS trustworthy for ordinary runtime code — the allocating driver
# prose (`driver.cppm`), the JSON/config/log implementation units — and that is
# where it has actually earned its keep: it found five unexercised arms of
# `describe()` and four untested level shortcuts in etc.log, all of which
# render text a user reads.
#
# So: treat a low number as a QUESTION ("is this compile-time tested, or
# genuinely unreached?"), never as a defect count, and never chase the total
# toward 100%. For compile-time code the equivalent evidence is static_assert
# density plus a compile-fail fixture per rule.
# ---------------------------------------------------------------------------
set -euo pipefail

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
build="${root}/build-coverage"
llvm_bin="/opt/homebrew/opt/llvm/bin"
profraw_dir="${build}/profraw"

cmake --preset coverage >/dev/null
cmake --build "${build}" >/dev/null

rm -rf "${profraw_dir}"
mkdir -p "${profraw_dir}"

# One raw profile per test process; %m keeps concurrent writers from colliding.
LLVM_PROFILE_FILE="${profraw_dir}/%m-%p.profraw" \
  ctest --test-dir "${build}" --output-on-failure >/dev/null

"${llvm_bin}/llvm-profdata" merge -sparse \
  "${profraw_dir}"/*.profraw -o "${build}/coverage.profdata"

# Every test binary contributes its own coverage mapping.
objects=()
while IFS= read -r binary; do
  objects+=(-object "${binary}")
done < <(find "${build}/tests" -type f -perm -111 -name 'etc_*_tests')

# Only this project's library sources are in scope: vendored dependencies, the
# test translation units, and the toolchain's own headers answer a different
# question than "which library code does the suite reach".
report_args=(
  "${objects[@]}"
  -instr-profile="${build}/coverage.profdata"
  -ignore-filename-regex='(vendor/|_deps/|catch2|/tests/|/opt/homebrew/|/Library/Developer/)'
)

if [[ "${1:-}" == "--uncovered" ]]; then
  "${llvm_bin}/llvm-cov" show "${report_args[@]}" \
    -show-line-counts-or-regions -region-coverage-lt=100
else
  "${llvm_bin}/llvm-cov" report "${report_args[@]}"
fi
