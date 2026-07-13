#!/usr/bin/env bash
#
# Prove that ~/.centurion/ is bind-mounted live into the centuriond container
# (ADR-0003; GAP-011/GAP-019; task config-bind-mount): a value written on the
# host is visible inside the container, and an edit on the host after the
# container has already started is visible after a container restart, with
# no image rebuild involved.
#
# This is an integration/compose smoke check (test-spec 470's
# test-surface-allocation table lists config-bind-mount as "edit + restart"
# under Integration/compose smoke, not a unit test) rather than a CTest case.
#
# Usage:
#   scripts/check-config-bind-mount.sh
#
# Leaves the host ~/.centurion/ directory and the compose stack running
# afterward (matching the existing `docker compose up -d` dev workflow); only
# the probe file this script created is removed.
#
set -euo pipefail

script_dir=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
repo_root=$(cd "$script_dir/.." && pwd)

if ! command -v docker >/dev/null 2>&1; then
  echo "error: docker not found on PATH" >&2
  exit 2
fi

host_centurion_dir="${HOME}/.centurion"
mkdir -p "$host_centurion_dir"
probe_file="$host_centurion_dir/.compose-bind-mount-probe"
container_probe_file="/home/centurion/.centurion/.compose-bind-mount-probe"

first_value="probe-$$-$(date +%s)"
second_value="${first_value}-updated"

cleanup() {
  rm -f "$probe_file"
}
trap cleanup EXIT

cd "$repo_root"

echo "== starting centuriond (and its dependency) =="
scripts/compose.sh up -d centuriond

echo "$first_value" >"$probe_file"

echo "== checking the host-written probe is visible in the running container =="
observed=$(scripts/compose.sh exec -T centuriond cat "$container_probe_file")
if [[ "$observed" != "$first_value" ]]; then
  echo "MISMATCH: expected '$first_value' inside the container, got '$observed'" >&2
  exit 1
fi
echo "OK: host-written value visible in container: $observed"

echo "== editing the host file and restarting the container =="
echo "$second_value" >"$probe_file"
scripts/compose.sh restart centuriond >/dev/null

observed_after_edit=""
for _ in $(seq 1 20); do
  if observed_after_edit=$(scripts/compose.sh exec -T centuriond cat "$container_probe_file" 2>/dev/null); then
    break
  fi
  sleep 0.5
done

if [[ "$observed_after_edit" != "$second_value" ]]; then
  echo "MISMATCH: expected '$second_value' inside the container after restart, got '$observed_after_edit'" >&2
  exit 1
fi
echo "OK: host edit visible in container after restart: $observed_after_edit"

echo "Config bind-mount check passed: ~/.centurion/ edits on the host are visible inside centuriond."
