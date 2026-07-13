#!/bin/sh

set -eu

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
repo_root=$(CDPATH= cd -- "$script_dir/.." && pwd)

if [ "$(uname -s)" != Linux ]; then
  echo "error: the container-built centurion CLI is a Linux binary and is not installed on $(uname -s)" >&2
  echo "build the macOS CLI natively with: cmake --preset debug && cmake --build --preset debug --target centurion-cli" >&2
  exit 2
fi

case ${CENTURION_LINUX_CLI_OUTPUT:-} in
  "") output_dir=$repo_root/build/linux-cli ;;
  /*) output_dir=$CENTURION_LINUX_CLI_OUTPUT ;;
  *) output_dir=$(pwd)/$CENTURION_LINUX_CLI_OUTPUT ;;
esac
mkdir -p "$output_dir"
output_dir=$(CDPATH= cd -- "$output_dir" && pwd)

CENTURION_LINUX_CLI_OUTPUT=$output_dir \
CENTURION_HOST_UID=$(id -u) \
CENTURION_HOST_GID=$(id -g) \
  docker compose --project-directory "$repo_root" --file "$repo_root/compose.yaml" \
    --profile linux-cli run --rm --no-deps centurion-linux-cli

test -x "$output_dir/centurion"
echo "Linux centurion CLI installed at $output_dir/centurion"
