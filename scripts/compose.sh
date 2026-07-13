#!/bin/sh

# Platform-aware Compose launcher required by ADR-0006. Compose cannot derive
# the invoking uid/gid portably, and macOS ids must not be treated as Linux VM
# ownership.
set -eu

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
repo_root=$(CDPATH= cd -- "$script_dir/.." && pwd)

case $(uname -s) in
  Linux)
    platform=linux
    host_uid=$(id -u)
    host_gid=$(id -g)
    if [ "$host_uid" = 0 ] || [ "$host_gid" = 0 ]; then
      echo "error: centuriond must be launched by a non-root Linux user" >&2
      exit 64
    fi
    ;;
  Darwin)
    platform=darwin
    host_uid=1000
    host_gid=1000
    ;;
  *)
    echo "error: unsupported host platform $(uname -s); expected Linux or Darwin" >&2
    exit 64
    ;;
esac

config_dir=$HOME/.centurion
if [ -L "$config_dir" ]; then
  echo "error: $config_dir must be a real directory, not a symlink" >&2
  exit 64
fi
if [ -e "$config_dir" ] && [ ! -d "$config_dir" ]; then
  echo "error: $config_dir must be a directory, not a file or special filesystem entry" >&2
  exit 64
fi
mkdir -p "$config_dir"
chmod 0700 "$config_dir"

if [ -L "$config_dir/config" ]; then
  echo "error: $config_dir/config must be a regular file, not a symlink" >&2
  exit 64
fi
if [ -e "$config_dir/config" ] && [ ! -f "$config_dir/config" ]; then
  echo "error: $config_dir/config must be a regular file, not a special filesystem entry" >&2
  exit 64
fi

# Compose has to know the daemon port before it creates the published-port
# rule. Resolve the same bounded three-tier contract used by centurion.config
# (default < config file < environment) here, then pass that host-facing value
# to Compose interpolation. ADR-0004 keeps the daemon/healthcheck/target fixed
# at 47932 inside the container. Python's JSON decoder is used instead
# of a shell text parser so whitespace, ordering, and unrelated future keys do
# not change the result. Duplicate `port` keys are rejected as ambiguous.
command -v python3 >/dev/null 2>&1 || {
  echo "error: python3 is required to resolve $config_dir/config for Compose" >&2
  exit 69
}

published_port=$(CENTURION_CONFIG_FILE="$config_dir/config" python3 - <<'PY'
import json
import os
import pathlib
import sys

default_port = 47932
config_path = pathlib.Path(os.environ["CENTURION_CONFIG_FILE"])


class JsonObject(list):
    pass


def fail(message: str) -> None:
    print(f"error: {message}", file=sys.stderr)
    raise SystemExit(64)


port = default_port
if config_path.exists():
    try:
        pairs = json.loads(config_path.read_text(encoding="utf-8"), object_pairs_hook=JsonObject)
    except (OSError, UnicodeError, json.JSONDecodeError) as error:
        fail(f"failed to parse {config_path}: {error}")
    if not isinstance(pairs, JsonObject):
        fail(f"{config_path}: root must be a JSON object")
    port_values = [value for key, value in pairs if key == "port"]
    if len(port_values) > 1:
        fail(f'{config_path}: duplicate "port" keys are ambiguous')
    if port_values:
        candidate = port_values[0]
        if isinstance(candidate, bool) or not isinstance(candidate, int):
            fail(f'{config_path}: "port" must be a JSON integer')
        if candidate < 1 or candidate > 65535:
            fail(f'{config_path}: "port" {candidate} is outside the valid TCP port range 1-65535')
        port = candidate

environment_port = os.environ.get("CENTURION_PORT")
if environment_port:
    if not environment_port.isascii() or not environment_port.isdecimal():
        fail(f"CENTURION_PORT={environment_port} is not a valid TCP port (1-65535)")
    candidate = int(environment_port, 10)
    if candidate < 1 or candidate > 65535:
        fail(f"CENTURION_PORT={environment_port} is not a valid TCP port (1-65535)")
    port = candidate

print(port)
PY
)

CENTURION_HOST_PLATFORM=$platform \
CENTURION_HOST_UID=$host_uid \
CENTURION_HOST_GID=$host_gid \
CENTURION_PUBLISHED_PORT=$published_port \
  exec docker compose --project-directory "$repo_root" --file "$repo_root/compose.yaml" "$@"
