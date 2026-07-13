#!/bin/sh
set -eu

# Exercise the complete supported endpoint-discovery path with an isolated
# Compose project and host config tree: launcher JSON resolution, daemon bind,
# in-container healthcheck, Docker target publication, bearer-token discovery,
# and a real authenticated centurion.v1 StartRun/GetRun exchange from the host.

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
repo_root=$(CDPATH= cd -- "$script_dir/.." && pwd)
tmp=$(mktemp -d)
original_home=${HOME:?HOME must be set}
export DOCKER_CONFIG=${DOCKER_CONFIG:-$original_home/.docker}
export COMPOSE_PROJECT_NAME="centurion-port-smoke-$$"
unset CENTURION_PORT

override_file=$tmp/compose.override.yaml
config_dir=$tmp/.centurion
mkdir -p "$config_dir"
chmod 0700 "$config_dir"

# The provider is reached only on the isolated Compose network during this
# smoke, so suppress its unrelated host OAuth/API publications. This permits
# the regression to run beside an operator's normal development stack.
printf '%s\n' \
  'services:' \
  '  centurion-cli-proxy-api:' \
  '    ports: !override []' >"$override_file"

cleanup() {
  HOME=$tmp "$repo_root/scripts/compose.sh" -f "$override_file" down -v >/dev/null 2>&1 || true
  rm -rf "$tmp"
}
trap cleanup EXIT HUP INT TERM

command -v python3 >/dev/null 2>&1 || {
  echo "error: python3 is required for the Compose port-override smoke" >&2
  exit 2
}
port=$(python3 - <<'PY'
import socket

with socket.socket() as listener:
    listener.bind(("127.0.0.1", 0))
    print(listener.getsockname()[1])
PY
)
[ "$port" != 47932 ] || { echo "error: ephemeral port unexpectedly matched the default" >&2; exit 1; }
printf '{"port": %s}\n' "$port" >"$config_dir/config"

cli=${CENTURION_CLI:-$repo_root/build/debug/bin/centurion}
[ -x "$cli" ] || {
  echo "error: host centurion CLI not found at $cli; build it or set CENTURION_CLI" >&2
  exit 2
}

echo "== starting isolated stack with config-file port $port =="
HOME=$tmp "$repo_root/scripts/compose.sh" -f "$override_file" up -d --build centuriond
container_id=$(HOME=$tmp "$repo_root/scripts/compose.sh" -f "$override_file" ps -q centuriond)
[ -n "$container_id" ] || { echo "error: centuriond container did not start" >&2; exit 1; }

health=
for _ in $(seq 1 60); do
  health=$(docker inspect --format '{{.State.Health.Status}}' "$container_id")
  [ "$health" = healthy ] && break
  [ "$health" = unhealthy ] && break
  sleep 1
done
[ "$health" = healthy ] || {
  HOME=$tmp "$repo_root/scripts/compose.sh" -f "$override_file" logs centuriond
  exit 1
}
echo "OK: daemon and in-container healthcheck agree on port $port"

published=$(docker inspect --format "{{(index (index .NetworkSettings.Ports \"47932/tcp\") 0).HostIp}}:{{(index (index .NetworkSettings.Ports \"47932/tcp\") 0).HostPort}}" "$container_id")
[ "$published" = "127.0.0.1:$port" ] || {
  echo "MISMATCH: expected loopback publication 127.0.0.1:$port, got $published" >&2
  exit 1
}
echo "OK: Docker publishes fixed target 47932 as host-loopback port $port"

start_output=$(HOME=$tmp "$cli" run start --config-dir "$config_dir" --input '{}')
run_id=${start_output%% *}
[ -n "$run_id" ] || { echo "MISMATCH: host CLI returned no run id: $start_output" >&2; exit 1; }
show_output=$(HOME=$tmp "$cli" run show --config-dir "$config_dir" "$run_id")
printf '%s\n' "$show_output" | grep -q "^run_id: $run_id$"
echo "OK: host CLI completed authenticated StartRun/GetRun RPCs on config port $port"

echo "Compose config-port override smoke passed."
