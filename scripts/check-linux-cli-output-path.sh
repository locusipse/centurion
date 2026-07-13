#!/bin/sh

set -eu

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
repo_root=$(CDPATH= cd -- "$script_dir/.." && pwd)
temp_dir=$(mktemp -d)
trap 'rm -rf "$temp_dir"' EXIT HUP INT TERM
fake_bin=$temp_dir/bin
mkdir -p "$fake_bin" "$temp_dir/caller"

cat >"$fake_bin/uname" <<'EOF'
#!/bin/sh
echo Linux
EOF
cat >"$fake_bin/docker" <<'EOF'
#!/bin/sh
printf '%s\n' "$CENTURION_LINUX_CLI_OUTPUT" >"$DOCKER_RECORD_DIR/output"
printf '%s\n' "$@" >"$DOCKER_RECORD_DIR/argv"
test "$CENTURION_HOST_UID" = "$(id -u)"
test "$CENTURION_HOST_GID" = "$(id -g)"
mkdir -p "$CENTURION_LINUX_CLI_OUTPUT/lib"
: >"$CENTURION_LINUX_CLI_OUTPUT/centurion"
chmod +x "$CENTURION_LINUX_CLI_OUTPUT/centurion"
EOF
chmod +x "$fake_bin/uname" "$fake_bin/docker"

relative_output=artifacts/linux-cli
expected_output=$temp_dir/caller/$relative_output
(
  cd "$temp_dir/caller"
  PATH="$fake_bin:$PATH" DOCKER_RECORD_DIR=$temp_dir \
    CENTURION_LINUX_CLI_OUTPUT=$relative_output \
    "$repo_root/scripts/install-container-cli.sh"
)

test "$(cat "$temp_dir/output")" = "$expected_output"
test -x "$expected_output/centurion"
expected_argv=$(cat <<EOF
compose
--project-directory
$repo_root
--file
$repo_root/compose.yaml
--profile
linux-cli
run
--rm
--no-deps
centurion-linux-cli
EOF
)
test "$(cat "$temp_dir/argv")" = "$expected_argv"
echo "Linux CLI output path is absolute and Compose is anchored to the repository"
