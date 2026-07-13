#!/bin/sh
set -eu

image=${1:-centuriond-runtime-missing-libcxx}
output=$(docker run --rm "$image" 2>&1) && {
  echo "expected $image to fail without libc++, but it exited successfully" >&2
  exit 1
}

printf '%s\n' "$output"
printf '%s\n' "$output" | grep -F 'libc++.so.1' >/dev/null || {
  echo "missing-libc++ failure did not name libc++.so.1" >&2
  exit 1
}
