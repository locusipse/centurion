#!/bin/sh
set -eu

# Credential-free release matrix. This deliberately never invokes provider
# authentication or a paid/live-provider smoke. Installed-stack checks use
# synthetic HOME/install roots, isolated Compose projects/ports, and the
# deterministic CLIProxyAPI-compatible fixture.
repo_root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)

(cd "$repo_root"
  buf format --diff --exit-code
  buf lint
  buf build
  buf breaking --against '.git#branch=origin/main'
)

for preset in debug asan release; do
  cmake --preset "$preset"
  cmake --build --preset "$preset"
  ctest --preset "$preset" --output-on-failure
done

doxygen "$repo_root/Doxyfile.lint"
"$repo_root/scripts/check-model-picker-host-e2e.sh"
"$repo_root/scripts/check-installed-stack.sh"
"$repo_root/scripts/check-linux-container-release.sh"

echo "OK: debug, unsuppressed ASan/UBSan, release, and Doxygen gates passed"
echo "OK: Protobuf format, lint, build, and released-baseline compatibility gates passed"
echo "OK: host-native, installed-stack, and Linux-container gates used only credential-free isolated fixtures"
echo "All release matrix gates passed"
