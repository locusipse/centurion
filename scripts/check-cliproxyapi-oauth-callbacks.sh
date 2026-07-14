#!/bin/sh
set -eu

# Probe the pinned image without credentials or host publications. Each login
# is stopped after it emits its authorization URL and opens its callback
# listener; no OAuth callback is sent and no authentication can complete.
repo_root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
image=eceasy/cli-proxy-api:v7.2.65
tmp=$(mktemp -d "${TMPDIR:-/tmp}/centurion-oauth-probe.XXXXXX")
container=

cleanup() {
  [ -z "$container" ] || docker rm --force "$container" >/dev/null 2>&1 || true
  rm -rf "$tmp"
}
trap cleanup EXIT HUP INT TERM

command -v docker >/dev/null 2>&1 || {
  echo "error: Docker is required for the CLIProxyAPI OAuth callback regression" >&2
  exit 2
}
docker image inspect "$image" >/dev/null 2>&1 || {
  echo "error: pinned image $image is not available locally" >&2
  exit 2
}

probe() {
  provider=$1 expected_port=$2 expected_path=$3
  state=$tmp/$provider
  mkdir -p "$state"
  container=centurion-oauth-probe-$provider-$$
  docker run --detach --name "$container" \
    --volume "$repo_root/dev/cliproxyapi/config.yaml:/CLIProxyAPI/config.yaml:ro" \
    "$image" /bin/sh -c 'umask 077; exec /CLIProxyAPI/CLIProxyAPI "$@"' \
    sh -no-browser "--$provider-login" >/dev/null

  ready=0
  for _ in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15; do
    docker logs "$container" >"$state/stdout" 2>"$state/stderr" || true
    if grep -q 'Waiting for .* authentication callback' "$state/stdout" "$state/stderr"; then
      ready=1
      break
    fi
    [ "$(docker inspect --format '{{.State.Running}}' "$container")" = true ] || break
    sleep 1
  done
  [ "$ready" = 1 ] || {
    echo "MISMATCH: $provider login did not become callback-ready within 15 seconds" >&2
    exit 1
  }

  redirect=$(python3 - "$state/stdout" "$state/stderr" <<'PY'
import pathlib
import sys
import urllib.parse

text = "\n".join(pathlib.Path(path).read_text(encoding="utf-8", errors="replace")
                 for path in sys.argv[1:])
for line in text.splitlines():
    if not line.startswith("https://"):
        continue
    values = urllib.parse.parse_qs(urllib.parse.urlsplit(line).query).get("redirect_uri", [])
    if len(values) == 1:
        print(values[0])
        raise SystemExit(0)
raise SystemExit(1)
PY
  ) || {
    echo "MISMATCH: $provider login emitted no parseable redirect_uri" >&2
    exit 1
  }
  [ "$redirect" = "http://localhost:$expected_port$expected_path" ] || {
    echo "MISMATCH: $provider redirect was $redirect, expected localhost:$expected_port$expected_path" >&2
    exit 1
  }

  expected_hex=$(printf '%04X' "$expected_port")
  listeners=$(docker exec "$container" sh -c 'cat /proc/net/tcp /proc/net/tcp6' |
    awk '$4 == "0A" {split($2, address, ":"); print address[2]}' | sort -u)
  [ "$listeners" = "$expected_hex" ] || {
    echo "MISMATCH: $provider listener ports were ${listeners:-none}, expected $expected_hex" >&2
    exit 1
  }

  docker rm --force "$container" >/dev/null
  container=
  echo "OK: $provider redirect and listener agree on loopback port $expected_port$expected_path"
}

probe codex 1455 /auth/callback
probe claude 54545 /callback
probe antigravity 51121 /oauth-callback
echo "All pinned CLIProxyAPI OAuth callback checks passed"
