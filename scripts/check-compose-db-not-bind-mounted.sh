#!/usr/bin/env bash
#
# Assert that compose.yaml's `centuriond` service mounts its SQLite database
# directory as a Docker named volume, never as a host bind mount (ADR-0003;
# GAP-014/task sqlite-named-volume). WAL shared-memory coordination does not
# survive the Docker Desktop virtiofs boundary, so a host bind mount at the
# database path is the one topology with a plausible corruption path — this
# is the guard that catches it if compose.yaml ever regresses.
#
# The named-volume mount itself landed with the M2 runtime-stage/compose
# change (`docker,compose: add centuriond runtime stage and compose service`);
# this script is the policy assertion for it (task sqlite-named-volume).
#
# Usage:
#   scripts/check-compose-db-not-bind-mounted.sh
#
# Exits non-zero with a diagnostic if the database path is ever bind-mounted,
# mounted more than once, or mounted under a different named volume than
# `centuriond-db`.
#
set -euo pipefail

script_dir=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
repo_root=$(cd "$script_dir/.." && pwd)

if ! command -v docker >/dev/null 2>&1; then
  echo "error: docker not found on PATH" >&2
  exit 2
fi

config_json=$(cd "$repo_root" && CLIPROXYAPI_PORT=018317 docker compose config --format json)

python3 - "$config_json" <<'PY'
import json
import sys

config = json.loads(sys.argv[1])
service = config.get("services", {}).get("centuriond")
if service is None:
    print("error: compose config has no 'centuriond' service", file=sys.stderr)
    sys.exit(2)
proxy = config.get("services", {}).get("centurion-cli-proxy-api")
if proxy is None:
    print("error: compose config has no 'centurion-cli-proxy-api' service", file=sys.stderr)
    sys.exit(2)
proxy_ports = proxy.get("ports", [])
actual_proxy_ports = {
    (port.get("host_ip"), int(port.get("published")), int(port.get("target")))
    for port in proxy_ports
}
if actual_proxy_ports != {("127.0.0.1", 18317, 8317)}:
    print(f"MISMATCH: long-running CLIProxyAPI ports were {actual_proxy_ports}", file=sys.stderr)
    sys.exit(1)

db_target = "/var/lib/centuriond"
volumes = service.get("volumes", [])

matches = [v for v in volumes if v.get("target") == db_target]
if not matches:
    print(f"error: no volume is mounted at {db_target}", file=sys.stderr)
    sys.exit(1)
if len(matches) != 1:
    print(f"error: expected exactly one mount at {db_target}, found {len(matches)}: {matches}", file=sys.stderr)
    sys.exit(1)

mount = matches[0]
if mount.get("type") != "volume":
    print(
        f"MISMATCH: {db_target} is mounted as type={mount.get('type')!r} "
        f"(source={mount.get('source')!r}) — the durable database must live in a "
        "Docker named volume, never a host bind mount (ADR-0003: WAL "
        "shared-memory coordination does not survive virtiofs).",
        file=sys.stderr,
    )
    sys.exit(1)
if mount.get("source") != "centuriond-db":
    print(
        f"MISMATCH: expected the named volume 'centuriond-db' at {db_target}, "
        f"found {mount.get('source')!r}",
        file=sys.stderr,
    )
    sys.exit(1)

# Defense in depth: no other bind mount on the service may overlap the
# database directory either (e.g. a stray host path mounted one level up).
for other in volumes:
    if other is mount:
        continue
    target = other.get("target", "")
    if other.get("type") == "bind" and (db_target == target or db_target.startswith(target.rstrip("/") + "/")):
        print(
            f"MISMATCH: bind mount at {target!r} (source={other.get('source')!r}) "
            f"overlaps the database path {db_target}",
            file=sys.stderr,
        )
        sys.exit(1)

print(f"OK: {db_target} is the named volume 'centuriond-db' — never a host bind mount.")
print("OK: real Compose model canonicalizes 018317 and publishes only API port 18317 for CLIProxyAPI.")
PY
