#!/bin/sh
set -eu

# Build the non-shipping Dockerfile release-gate stage. The stage configures,
# builds, and tests daemon + CLI under the pinned Linux toolchain, then installs
# both binaries and all reversible migrations to an isolated prefix, then runs
# migration/CLI probes exclusively from that installed artifact.
repo_root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
nonce=$(printf '%s-%s' "$$" "$(date +%s)" | tr -cd '0-9-')
image=centurion-linux-release-gate:$nonce
image_owned=0

cleanup() {
  status=$?
  if [ "$image_owned" = 1 ]; then
    docker image rm "$image" >/dev/null 2>&1 || :
  fi
  return "$status"
}
trap cleanup EXIT HUP INT TERM

docker version >/dev/null 2>&1 || {
  echo "linux container release gate error: a reachable Docker engine is required" >&2
  exit 1
}

docker build --file "$repo_root/docker/centuriond.Dockerfile" \
  --target release-gate --tag "$image" "$repo_root"
image_owned=1
docker image inspect "$image" >/dev/null

echo "OK: pinned Linux container toolchain built daemon, CLI, and tests"
echo "OK: isolated CMake install contains the exact 15 reversible migrations"
echo "OK: installed daemon recorded exactly 15 ordered successful migrations"
echo "All Linux container release gates passed"
