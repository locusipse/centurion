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

validate_tcp_port() {
  variable=$1 value=$2
  case $value in
    ''|*[!0-9]*) echo "error: $variable=$value is not a valid TCP port (1-65535)" >&2; exit 64 ;;
  esac
  canonical=$value
  while [ "${canonical#0}" != "$canonical" ]; do canonical=${canonical#0}; done
  [ -n "$canonical" ] || canonical=0
  if ! { [ "$canonical" -ge 1 ] 2>/dev/null && [ "$canonical" -le 65535 ] 2>/dev/null; }; then
    echo "error: $variable=$value is not a valid TCP port (1-65535)" >&2
    exit 64
  fi
  printf '%s\n' "$canonical"
}

proxy_port=$(validate_tcp_port CLIPROXYAPI_PORT "${CLIPROXYAPI_PORT:-18317}")
if [ "$proxy_port" = "$published_port" ]; then
  echo "error: CLIProxyAPI API and daemon host ports must be distinct" >&2
  exit 64
fi

compose() {
  CENTURION_HOST_PLATFORM=$platform \
  CENTURION_HOST_UID=$host_uid \
  CENTURION_HOST_GID=$host_gid \
  CENTURION_PUBLISHED_PORT=$published_port \
  CLIPROXYAPI_PORT=$proxy_port \
    docker compose --project-directory "$repo_root" --file "$repo_root/compose.yaml" "$@"
}

authenticate() {
  provider=$1
  case $provider in
    codex) callback_port=1455; login_flag=--codex-login ;;
    claude) callback_port=54545; login_flag=--claude-login ;;
    antigravity) callback_port=51121; login_flag=--antigravity-login ;;
    *) echo "error: unsupported provider '$provider'; expected codex, claude, or antigravity" >&2; exit 64 ;;
  esac

  service=centurion-cli-proxy-api
  auth_container=centurion-dev-centurion-cli-proxy-api-1
  auth_image=eceasy/cli-proxy-api:v7.2.65
  if [ -n "${CLIPROXYAPI_IMAGE+x}" ] && [ "$CLIPROXYAPI_IMAGE" != "$auth_image" ]; then
    echo "error: auth requires the callback-proven image $auth_image; CLIPROXYAPI_IMAGE overrides apply only to ordinary stack commands" >&2
    exit 64
  fi
  auth_lock=$config_dir/.cli-proxy-api-auth.lock
  auth_lock_held=0
  pending_auth_signal=0
  release_auth_lock() {
    [ "$auth_lock_held" = 1 ] || return 0
    if rmdir "$auth_lock" 2>/dev/null; then
      auth_lock_held=0
      return 0
    fi
    return 1
  }
  cleanup_precreation() {
    release_auth_lock ||
      echo "error: could not release the provider authentication lifecycle lock" >&2
  }
  interrupted_precreation() {
    signal_status=$1
    cleanup_precreation
    trap - EXIT HUP INT TERM
    exit "$signal_status"
  }
  trap 'cleanup_precreation' EXIT
  trap 'pending_auth_signal=129' HUP
  trap 'pending_auth_signal=130' INT
  trap 'pending_auth_signal=143' TERM
  if ! mkdir -m 0700 "$auth_lock" 2>/dev/null; then
    trap - EXIT HUP INT TERM
    echo "error: another provider authentication lifecycle owns $auth_lock" >&2
    exit 75
  fi
  auth_lock_held=1
  trap 'interrupted_precreation 129' HUP
  trap 'interrupted_precreation 130' INT
  trap 'interrupted_precreation 143' TERM
  [ "$pending_auth_signal" = 0 ] || interrupted_precreation "$pending_auth_signal"
  proxy_id=
  proxy_existed=0
  proxy_running=0
  proxy_id=$(compose ps --all --quiet "$service")
  [ -z "$proxy_id" ] || proxy_existed=1
  proxy_running_id=$(compose ps --quiet "$service") || {
    echo "error: could not determine whether the canonical CLIProxyAPI container is running; it was left unchanged" >&2
    exit 75
  }
  [ -z "$proxy_running_id" ] || proxy_running=1

  inspect_auth_labels() {
    docker inspect --format '{{.Id}} {{index .Config.Labels "com.docker.compose.project"}} {{index .Config.Labels "com.docker.compose.service"}} {{index .Config.Labels "com.docker.compose.oneoff"}} {{with index .Config.Labels "io.centurion.auth.nonce"}}{{.}}{{end}}' "$1"
  }
  if [ "$proxy_existed" = 1 ]; then
    proxy_labels=$(inspect_auth_labels "$proxy_id") || {
      echo "error: could not prove ownership of the canonical CLIProxyAPI container; it was left unchanged" >&2
      exit 75
    }
    case $proxy_labels in
      "$proxy_id centurion-dev $service False "|"$proxy_id centurion-dev $service false ") ;;
      *) echo "error: canonical CLIProxyAPI ownership labels do not match; it was left unchanged" >&2; exit 75 ;;
    esac
  fi
  named_id=$(docker inspect --format '{{.Id}}' "$auth_container" 2>/dev/null || true)
  if [ -n "$named_id" ] && { [ "$proxy_existed" != 1 ] || [ "$named_id" != "$proxy_id" ]; }; then
    echo "error: container name $auth_container is already owned by an unrelated container; refusing authentication" >&2
    exit 75
  fi

  restore_proxy() {
    restore_status=0
    if [ "$proxy_existed" = 1 ]; then
      compose create "$service" >/dev/null || restore_status=$?
    fi
    if [ "$proxy_running" = 1 ]; then
      compose start "$service" >/dev/null || restore_status=$?
    fi
    return "$restore_status"
  }
  auth_id=
  auth_nonce=$(python3 - <<'PY'
import secrets
print(secrets.token_hex(16))
PY
  )
  cleanup_armed=0
  auth_creation_started=0
  capture_matching_auth() {
    candidate_id=$1
    candidate_labels=$(inspect_auth_labels "$candidate_id" 2>/dev/null) || candidate_labels=
    case $candidate_labels in
      "$candidate_id centurion-dev $service True $auth_nonce"|"$candidate_id centurion-dev $service true $auth_nonce")
        auth_id=$candidate_id ;;
      *)
        echo "error: could not prove ownership of the authentication container; retaining its lifecycle lock" >&2
        return 75 ;;
    esac
  }
  reconcile_auth() {
    [ -z "$auth_id" ] || return 0
    if candidate_id=$(docker inspect --format '{{.Id}}' "$auth_container" 2>/dev/null); then
      [ -n "$candidate_id" ] || {
        echo "error: authentication container discovery returned an empty identity; retaining its lifecycle lock" >&2
        return 75
      }
      capture_matching_auth "$candidate_id"
      return
    fi
    candidate_ids=$(docker ps --all --quiet --filter "name=^/${auth_container}$" 2>/dev/null) || {
      echo "error: could not prove authentication container ownership or absence; retaining its lifecycle lock" >&2
      return 75
    }
    [ -n "$candidate_ids" ] || return 0
    case $candidate_ids in
      *[!0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ_.:-]*)
        echo "error: authentication container discovery was ambiguous; retaining its lifecycle lock" >&2
        return 75 ;;
    esac
    capture_matching_auth "$candidate_ids"
  }
  cleanup_auth() {
    cleanup_status=0
    if [ "$cleanup_armed" = 1 ]; then
      if [ "$auth_creation_started" = 1 ] && [ -z "$auth_id" ]; then
        reconcile_auth || cleanup_status=$?
      fi
      if [ "$cleanup_status" = 0 ] && [ -n "$auth_id" ]; then
        current_labels=$(inspect_auth_labels "$auth_id" 2>/dev/null) || current_labels=
        case $current_labels in
          "$auth_id centurion-dev $service True $auth_nonce"|"$auth_id centurion-dev $service true $auth_nonce")
            docker rm --force "$auth_id" >/dev/null || cleanup_status=$? ;;
          *)
            echo "error: refusing to remove unproven authentication container $auth_id" >&2
            cleanup_status=75 ;;
        esac
      fi
      if [ "$cleanup_status" = 0 ]; then
        restore_proxy || cleanup_status=$?
        cleanup_armed=0
      fi
    fi
    [ "$cleanup_armed" = 1 ] || release_auth_lock || true
    return "$cleanup_status"
  }
  interrupted() {
    signal_status=$1
    cleanup_auth || echo "error: could not restore the canonical CLIProxyAPI after interrupted authentication" >&2
    trap - EXIT HUP INT TERM
    exit "$signal_status"
  }
  trap 'cleanup_auth || echo "error: could not restore the canonical CLIProxyAPI during authentication cleanup" >&2' EXIT
  trap 'interrupted 129' HUP
  trap 'interrupted 130' INT
  trap 'interrupted 143' TERM

  cleanup_armed=1
  if [ "$proxy_running" = 1 ]; then
    compose stop "$service" >/dev/null
  fi
  if [ "$proxy_existed" = 1 ]; then
    compose rm --force --stop "$service" >/dev/null
  fi

  auth_status=0
  auth_creation_started=1
  auth_id=$(CLIPROXYAPI_IMAGE=$auth_image compose run --detach --no-deps \
    --name "$auth_container" --label "io.centurion.auth.nonce=$auth_nonce" \
    --publish "127.0.0.1:$callback_port:$callback_port" "$service" \
    /bin/sh -c 'umask 077; exec /CLIProxyAPI/CLIProxyAPI "$@"' \
    sh -no-browser "$login_flag") || auth_status=$?
  case $auth_status in
    129|130|143) interrupted "$auth_status" ;;
  esac
  if [ "$auth_status" = 0 ]; then
    created_labels=$(inspect_auth_labels "$auth_id" 2>/dev/null) || created_labels=
    case $created_labels in
      "$auth_id centurion-dev $service True $auth_nonce"|"$auth_id centurion-dev $service true $auth_nonce") ;;
      *) echo "error: Compose created an authentication container whose ownership could not be proven" >&2; auth_status=75 ;;
    esac
  fi
  if [ "$auth_status" = 0 ]; then
    docker logs --follow "$auth_id" || auth_status=$?
    if [ "$auth_status" = 0 ]; then
      auth_status=$(docker wait "$auth_id") || auth_status=$?
    fi
  fi
  restore_status=0
  cleanup_auth || restore_status=$?
  trap - EXIT HUP INT TERM
  [ "$restore_status" = 0 ] || {
    echo "error: provider authentication finished but the canonical CLIProxyAPI could not be restored" >&2
    exit "$restore_status"
  }
  return "$auth_status"
}

if [ "${1:-}" = auth ]; then
  [ "$#" -eq 2 ] || {
    echo "usage: scripts/compose.sh auth {codex|claude|antigravity}" >&2
    exit 64
  }
  authenticate "$2"
else
  compose "$@"
fi
