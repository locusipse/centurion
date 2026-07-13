#!/bin/sh

set -eu

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
repo_root=$(CDPATH= cd -- "$script_dir/.." && pwd)
fake_bin=$(mktemp -d)
trap 'rm -rf "$fake_bin"' EXIT HUP INT TERM

cat >"$fake_bin/uname" <<'EOF'
#!/bin/sh
echo Darwin
EOF
cat >"$fake_bin/docker" <<'EOF'
#!/bin/sh
echo "docker must not be invoked by the macOS gate" >&2
exit 99
EOF
chmod +x "$fake_bin/uname" "$fake_bin/docker"

set +e
output=$(PATH="$fake_bin:$PATH" "$repo_root/scripts/install-container-cli.sh" 2>&1)
status=$?
set -e

test "$status" -eq 2
printf '%s\n' "$output" | grep -F "not installed on Darwin" >/dev/null
printf '%s\n' "$output" | grep -F "build the macOS CLI natively" >/dev/null
echo "Linux CLI platform gate rejects macOS before invoking Docker"
