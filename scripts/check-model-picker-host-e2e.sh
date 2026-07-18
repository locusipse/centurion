#!/bin/sh
set -eu

# Credential-free host-native scenario matrix. The selected black-box cases
# start the real daemon/CLI boundaries against deterministic CLIProxyAPI
# fixtures and retain their durable SQLite or PTY oracles.
repo_root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
build_dir=${CENTURION_E2E_BUILD_DIR:-$repo_root/build/debug}

fail() { echo "host model-picker e2e error: $*" >&2; exit 1; }

for binary in centurion_daemon_tests centurion_console_service_tests centurion_cli_tests; do
  test -x "$build_dir/bin/$binary" || fail "missing $build_dir/bin/$binary; build the selected preset first"
done

python3 "$repo_root/tests/fakes/cliproxyapi_contract_test.py"

"$build_dir/bin/centurion_daemon_tests" \
  'interactive Auto distinguishes short and long rate limits*',\
'workflow admission freezes empty tools*',\
'daemon restart closes a terminal child-fault*' --reporter compact

"$build_dir/bin/centurion_console_service_tests" \
  'models commands persist renderer-neutral*',\
'typed console model selection*',\
'selection committed during an active turn*' --reporter compact

"$build_dir/bin/centurion_cli_tests" \
  'TUI Ctrl-P model picker*',\
'open model picker turns catalog watch*',\
'model picker and REPL share daemon selection*' --reporter compact

echo "OK: host-native multi-provider fixtures, Auto fallback, pin blocking, ambiguity recovery, list/explain/select, picker refresh, reconnect, and isolation passed"
echo "All 9 host-native model-picker scenarios passed"
