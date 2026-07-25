#!/bin/sh

set -eu

repo_root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
tmp_unresolved=$(mktemp -d "${TMPDIR:-/tmp}/centurion-installer.XXXXXX")
tmp=$(CDPATH= cd -- "$tmp_unresolved" && pwd -P)
trap 'rm -rf "$tmp"' EXIT HUP INT TERM

fixture=$tmp/repo
home=$tmp/home
fake_bin=$tmp/bin
docker_state=$tmp/docker-state
docker_log=$tmp/docker-invocations
revision=0123456789abcdef0123456789abcdef01234567
image_id=sha256:aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa
replacement_image_id=sha256:bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb
cli_invoked=$tmp/cli-invoked
mkdir -p "$fixture/scripts" "$fixture/packaging/installed" "$fixture/docker" "$home" "$fake_bin"
cp "$repo_root/scripts/install.sh" "$fixture/scripts/install.sh"
cp "$repo_root/packaging/installed/compose.yaml" "$fixture/packaging/installed/compose.yaml"
cp "$repo_root/packaging/installed/compose.remote-tls.yaml" "$fixture/packaging/installed/compose.remote-tls.yaml"
cp "$repo_root/packaging/installed/cli-proxy-api-config.yaml" \
  "$fixture/packaging/installed/cli-proxy-api-config.yaml"
cp "$repo_root/packaging/installed/centurion-stack" \
  "$fixture/packaging/installed/centurion-stack"
: >"$fixture/docker/centuriond.Dockerfile"
chmod 0755 "$fixture/packaging/installed/centurion-stack"

test_python=$tmp/test-python
mkdir "$test_python"
cat >"$test_python/sitecustomize.py" <<'PY'
import os
import pathlib
import time

_original_link = os.link
_original_lstat = pathlib.Path.lstat
_lock_lstat_count = 0

prehelper_kind = os.environ.get("TEST_CONFIG_PREHELPER_KIND", "")
prehelper_destination = os.environ.get("CENTURION_CONFIG_DEST", "")
if prehelper_kind and prehelper_destination:
    if prehelper_kind != "symlink":
        raise RuntimeError(f"unknown pre-helper config kind {prehelper_kind}")
    os.symlink(os.environ["TEST_CONFIG_RACE_TARGET"], prehelper_destination)

config_temp_sentinel = os.environ.get("TEST_CONFIG_TEMP_SENTINEL", "")
config_temp_name = os.environ.get("CENTURION_CONFIG_TEMP", "")
config_directory = os.environ.get("CENTURION_CONFIG_DIR", "")
if config_temp_sentinel and config_temp_name and config_directory:
    pathlib.Path(config_directory, config_temp_name).write_text(
        config_temp_sentinel, encoding="utf-8")

def link(source, destination, *args, **kwargs):
    kind = os.environ.get("TEST_CONFIG_RACE_KIND", "")
    destination_path = os.fspath(destination)
    config_destination = os.environ.get("CENTURION_CONFIG_DEST", "")
    if (kind and config_destination
            and os.path.basename(destination_path) == os.path.basename(config_destination)):
        os.environ["TEST_CONFIG_RACE_KIND"] = ""
        destination_path = config_destination
        if kind == "symlink":
            os.symlink(os.environ["TEST_CONFIG_RACE_TARGET"], destination_path)
        elif kind == "fifo":
            os.mkfifo(destination_path, 0o600)
        elif kind == "hardlink":
            peer = destination_path + ".raced-peer"
            descriptor = os.open(peer, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
            os.close(descriptor)
            _original_link(peer, destination_path)
        elif kind == "mode":
            descriptor = os.open(destination_path, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
            os.close(descriptor)
            os.chmod(destination_path, 0o644)
        else:
            raise RuntimeError(f"unknown config-race kind {kind}")
    return _original_link(source, destination, *args, **kwargs)

def lstat(self, *args, **kwargs):
    global _lock_lstat_count
    info = _original_lstat(self, *args, **kwargs)
    barrier = os.environ.get("TEST_STALE_RACE_DIR", "")
    if barrier and self.name == ".install.lock":
        _lock_lstat_count += 1
        # The rejected unlink protocol inspected the owner record first, then
        # inspected the pathname immediately before unlink. Freeze both old
        # contenders after that second observation; release the slow one only
        # after the fast one has had time to publish its own live lock.
        if _lock_lstat_count == 2:
            role = os.environ["TEST_STALE_RACE_ROLE"]
            pathlib.Path(barrier, role).touch()
            while not (pathlib.Path(barrier, "fast").exists()
                       and pathlib.Path(barrier, "slow").exists()):
                time.sleep(0.01)
            if role == "slow":
                time.sleep(0.4)
    return info

os.link = link
pathlib.Path.lstat = lstat
PY

cat >"$fake_bin/git" <<EOF
#!/bin/sh
case "\$*" in
  *rev-parse*) echo \${TEST_REVISION:-$revision} ;;
  *status*) : ;;
  *) exit 2 ;;
esac
EOF

cat >"$fake_bin/uname" <<'EOF'
#!/bin/sh
echo "${TEST_UNAME:-Darwin}"
EOF

cat >"$fake_bin/cmake" <<'EOF'
#!/bin/sh
[ "${TEST_CMAKE_FAIL:-0}" = 0 ] || exit 42
if [ -n "${TEST_CMAKE_BLOCK_DIR:-}" ]; then
  mkdir -p "$TEST_CMAKE_BLOCK_DIR"
  : >"$TEST_CMAKE_BLOCK_DIR/ready"
  while [ ! -e "$TEST_CMAKE_BLOCK_DIR/continue" ]; do sleep 0.05; done
fi
case "$*" in
  *--build*)
    mkdir -p build/release/bin
    cat >build/release/bin/centurion <<'CLI'
#!/bin/sh
case "${1:-}" in
  --help) exit 0 ;;
  repl) echo 'usage: centurion repl [--config-dir <path>] [--session <id>]' >&2 ;;
  tui) echo 'usage: centurion tui [--config-dir <path>] [--session <id>]' >&2 ;;
esac
exit 2
CLI
    chmod 0755 build/release/bin/centurion
    ;;
  *) : ;;
esac
EOF

cat >"$fake_bin/docker" <<'EOF'
#!/bin/sh
set -eu
state=${TEST_DOCKER_STATE:?}
log=${TEST_DOCKER_LOG:?}
image_id=${TEST_IMAGE_ID:?}
printf '%s\n' "$*" >>"$log"
if [ "${1:-} ${2:-}" = "compose version" ] \
    && [ -n "${TEST_DOCKER_CREATE_STAGE_SENTINEL:-}" ]; then
  stage=${CENTURION_INSTALL_ROOT:?}/.staging-${TEST_REVISION:?}-$PPID
  mkdir "$stage"
  printf '%s\n' "$TEST_DOCKER_CREATE_STAGE_SENTINEL" >"$stage/sentinel"
fi
case "${1:-} ${2:-}" in
  "compose version") exit 0 ;;
  "build --file")
    tag=
    while [ "$#" -gt 0 ]; do
      if [ "$1" = --tag ]; then shift; tag=$1; fi
      shift
    done
    if [ -n "${TEST_DOCKER_BLOCK_DIR:-}" ]; then
      mkdir -p "$TEST_DOCKER_BLOCK_DIR"
      : >"$TEST_DOCKER_BLOCK_DIR/ready"
      while [ ! -e "$TEST_DOCKER_BLOCK_DIR/continue" ]; do sleep 0.05; done
    fi
    if [ -n "${TEST_DOCKER_REENTER_RESULT:-}" ] && [ ! -e "$TEST_DOCKER_REENTER_RESULT" ]; then
      : >"$TEST_DOCKER_REENTER_RESULT"
      set +e
      "$TEST_INSTALLER_SCRIPT" >"$TEST_DOCKER_REENTER_RESULT.out" 2>&1
      reenter_status=$?
      set -e
      echo "$reenter_status" >"$TEST_DOCKER_REENTER_RESULT"
    fi
    echo "$tag=$image_id" >>"$state"
    exit 0
    ;;
  "image inspect")
    last=
    for argument in "$@"; do last=$argument; done
    case $last in
      centuriond:install-*)
        if [ -n "${TEST_PREEXIST_TEMP_ID:-}" ]; then
          echo "$TEST_PREEXIST_TEMP_ID"
          exit 0
        fi
        ;;
    esac
    if [ "${TEST_SWAP_DAEMON_TAG_ON_CAPABILITY:-0}" = 1 ]; then
      case "$*" in
        *io.centurion.capability.console*)
          echo "centuriond:local-${TEST_REVISION:-0123456789abcdef0123456789abcdef01234567}=${TEST_REPLACEMENT_IMAGE_ID:?}" >>"$state"
          ;;
      esac
    fi
    case $last in
      "$TEST_IMAGE_ID"|"${TEST_REPLACEMENT_IMAGE_ID:-}") value=$last ;;
      *) value=$(awk -F= -v tag="$last" '$1 == tag { value=$2 } END { if (value != "") print value }' "$state" 2>/dev/null || :) ;;
    esac
    [ -n "$value" ] || exit 1
    case "$*" in
      *io.centurion.capability.console.command-catalog*) echo "${TEST_DAEMON_COMMAND_CATALOG_CAPABILITY:-9}" ;;
      *io.centurion.capability.console*) echo "${TEST_DAEMON_CONSOLE_CAPABILITY:-1}" ;;
      *) echo "$value" ;;
    esac
    ;;
  "image tag")
    source=$3
    target=$4
    value=$(awk -F= -v tag="$source" '$1 == tag { value=$2 } END { print value }' "$state")
    echo "$target=$value" >>"$state"
    ;;
  "image rm")
    target=$3
    awk -F= -v tag="$target" '$1 != tag' "$state" >"$state.tmp"
    mv "$state.tmp" "$state"
    exit 0
    ;;
  "run --rm")
    output=
    for argument in "$@"; do
      case $argument in *:/output) output=${argument%:/output} ;; esac
    done
    mkdir -p "$output/lib"
    cat >"$output/centurion" <<'CLI'
#!/bin/sh
test -f "$(dirname "$0")/../lib/libc++.so.1"
: >"${TEST_CLI_INVOKED:?}"
case "${1:-}" in
  --help) exit 0 ;;
  repl) echo 'usage: centurion repl [--config-dir <path>] [--session <id>]' >&2 ;;
  tui) echo 'usage: centurion tui [--config-dir <path>] [--session <id>]' >&2 ;;
  *) echo centurion fixture ;;
esac
exit 2
CLI
    printf 'runtime\n' >"$output/lib/libc++.so.1.0"
    ln -s libc++.so.1.0 "$output/lib/libc++.so.1"
    chmod 0755 "$output/centurion"
    ;;
  *) echo "unexpected docker invocation: $*" >&2; exit 2 ;;
esac
EOF
chmod 0755 "$fake_bin/git" "$fake_bin/uname" "$fake_bin/cmake" "$fake_bin/docker"
: >"$docker_state"
: >"$docker_log"

run_installer() {
  HOME=${TEST_HOME:-$home} CENTURION_INSTALL_ROOT=${TEST_INSTALL_ROOT:-$home/.centurion} \
    PATH="$fake_bin:$PATH" TEST_DOCKER_STATE=$docker_state TEST_IMAGE_ID=$image_id \
    TEST_DOCKER_LOG=$docker_log TEST_PREEXIST_TEMP_ID=${TEST_PREEXIST_TEMP_ID:-} \
    TEST_DOCKER_CREATE_STAGE_SENTINEL=${TEST_DOCKER_CREATE_STAGE_SENTINEL:-} \
    TEST_REVISION=${TEST_REVISION:-$revision} TEST_CMAKE_FAIL=${TEST_CMAKE_FAIL:-0} \
    TEST_CMAKE_BLOCK_DIR=${TEST_CMAKE_BLOCK_DIR:-} \
    TEST_DOCKER_BLOCK_DIR=${TEST_DOCKER_BLOCK_DIR:-} \
    PYTHONPATH=${TEST_PYTHONPATH:-} TEST_CONFIG_RACE_KIND=${TEST_CONFIG_RACE_KIND:-} \
    TEST_CONFIG_TEMP_SENTINEL=${TEST_CONFIG_TEMP_SENTINEL:-} \
    TEST_CONFIG_PREHELPER_KIND=${TEST_CONFIG_PREHELPER_KIND:-} \
    TEST_CONFIG_RACE_TARGET=${TEST_CONFIG_RACE_TARGET:-$tmp/config-race-target} \
    TEST_STALE_RACE_DIR=${TEST_STALE_RACE_DIR:-} \
    TEST_STALE_RACE_ROLE=${TEST_STALE_RACE_ROLE:-} \
    TEST_DOCKER_REENTER_RESULT=${TEST_DOCKER_REENTER_RESULT:-} \
    TEST_DAEMON_CONSOLE_CAPABILITY=${TEST_DAEMON_CONSOLE_CAPABILITY:-1} \
    TEST_DAEMON_COMMAND_CATALOG_CAPABILITY=${TEST_DAEMON_COMMAND_CATALOG_CAPABILITY:-9} \
    TEST_SWAP_DAEMON_TAG_ON_CAPABILITY=${TEST_SWAP_DAEMON_TAG_ON_CAPABILITY:-0} \
    TEST_REPLACEMENT_IMAGE_ID=$replacement_image_id \
    TEST_INSTALLER_SCRIPT=$fixture/scripts/install.sh \
    TEST_CLI_INVOKED=$cli_invoked \
    "$fixture/scripts/install.sh"
}

config_seed=$fixture/packaging/installed/cli-proxy-api-config.yaml
cp "$config_seed" "$tmp/config-seed.yaml"
rm "$config_seed"
mkdir "$config_seed"
if run_installer >"$tmp/config-seed-failure.out" 2>&1; then
  echo "expected an unreadable config seed to fail before publication" >&2
  exit 1
fi
test ! -e "$home/.centurion/cli-proxy-api/config.yaml"
if find "$home/.centurion/cli-proxy-api" -name '.config.yaml.seed.*' -print | grep . >/dev/null; then
  echo "failed config seed left a partial installer temp file" >&2
  exit 1
fi
rmdir "$config_seed"
cp "$tmp/config-seed.yaml" "$config_seed"

for config_race_kind in symlink fifo hardlink mode; do
  rm -rf "$home/.centurion"
  : >"$docker_state"
  : >"$tmp/config-race-target"
  if TEST_PYTHONPATH=$test_python TEST_CONFIG_RACE_KIND=$config_race_kind \
      run_installer >"$tmp/config-race-$config_race_kind.out" 2>&1; then
    echo "expected unsafe raced config destination $config_race_kind to fail" >&2
    exit 1
  fi
  grep -E "unsafe CLIProxyAPI configuration|must be a uniquely linked, owner-owned regular file with mode 0600" \
    "$tmp/config-race-$config_race_kind.out" >/dev/null
done
unset TEST_PYTHONPATH TEST_CONFIG_RACE_KIND
rm -rf "$home/.centurion"
: >"$docker_state"
echo "OK: config no-clobber publication rejects raced symlink, FIFO, hardlink, and unsafe-mode winners"

: >"$tmp/config-race-target"
if TEST_PYTHONPATH=$test_python TEST_CONFIG_PREHELPER_KIND=symlink \
    run_installer >"$tmp/config-prehelper-symlink.out" 2>&1; then
  echo "expected an unsafe config injected before the atomic helper to fail" >&2
  exit 1
fi
grep -E "unsafe CLIProxyAPI configuration|must be a uniquely linked, owner-owned regular file with mode 0600" \
  "$tmp/config-prehelper-symlink.out" >/dev/null
unset TEST_PYTHONPATH TEST_CONFIG_PREHELPER_KIND
rm -rf "$home/.centurion"
: >"$docker_state"
echo "OK: unconditional config helper rejects an unsafe object injected before its former shell existence decision"

docker_lines_before=$(wc -l <"$docker_log" | tr -d ' ')
if TEST_PYTHONPATH=$test_python TEST_CONFIG_TEMP_SENTINEL=operator-owned \
    run_installer >"$tmp/config-temp-collision.out" 2>&1; then
  echo "expected a pre-existing config publication temp to fail" >&2
  exit 1
fi
unset TEST_PYTHONPATH TEST_CONFIG_TEMP_SENTINEL
config_temp_collision=$(find "$home/.centurion/cli-proxy-api" \
  -name '.config.yaml.seed.*' -type f -print)
test -n "$config_temp_collision"
test "$(cat "$config_temp_collision")" = operator-owned
test "$(wc -l <"$docker_log" | tr -d ' ')" = "$docker_lines_before"
rm -rf "$home/.centurion"
: >"$docker_state"

stage_collision_home=$tmp/stage-collision-home
mkdir "$stage_collision_home"
chmod 0700 "$stage_collision_home"
if TEST_HOME=$stage_collision_home \
    TEST_INSTALL_ROOT=$stage_collision_home/.centurion \
    TEST_DOCKER_CREATE_STAGE_SENTINEL=operator-owned \
    run_installer >"$tmp/stage-collision.out" 2>&1; then
  echo "expected a pre-existing staging directory to fail" >&2
  exit 1
fi
unset TEST_HOME TEST_INSTALL_ROOT TEST_DOCKER_CREATE_STAGE_SENTINEL
stage_collision=$(find "$stage_collision_home/.centurion" \
  -name ".staging-$revision-*" -type d -print)
test -n "$stage_collision"
test "$(cat "$stage_collision/sentinel")" = operator-owned

output=$(run_installer)
release=$home/.centurion/releases/$revision
test -x "$release/bin/centurion"
test -x "$release/bin/centurion-stack"
test -f "$release/compose.yaml"
test -f "$release/compose.remote-tls.yaml"
test -f "$release/release.env"
test "$(readlink "$home/.centurion/current")" = "releases/$revision"
test "$(readlink "$home/.centurion/bin")" = "current/bin"
python3 - "$home/.centurion" "$release" <<'PY'
import json
import pathlib
import re
import stat
import sys

root = pathlib.Path(sys.argv[1])
release = pathlib.Path(sys.argv[2])
for path in (root, root / "releases", release, root / "cli-proxy-api",
             root / "cli-proxy-api/auth", root / "cli-proxy-api/logs"):
    assert stat.S_IMODE(path.stat().st_mode) == 0o700, path
assert stat.S_IMODE((root / "cli-proxy-api/config.yaml").stat().st_mode) == 0o600
assert json.loads((root / "config").read_text()) == {}
assert stat.S_IMODE((root / "config").stat().st_mode) == 0o600
token = (root / "token").read_text().rstrip("\r\n")
assert re.fullmatch(r"[0-9a-f]{64}", token)
assert stat.S_IMODE((root / "token").stat().st_mode) == 0o600
digest_document = json.loads((release / "release-digests.json").read_text())
assert digest_document["directories"] == ["bin", "lib"]
assert set(digest_document["assets"]) == {
    "bin/centurion", "bin/centurion-stack", "compose.yaml", "compose.remote-tls.yaml", "release.env", "release.json"
}
assert (release / "lib").is_dir()
PY
printf '%s\n' "$output" | grep -F "shell startup files were not modified" >/dev/null
echo "OK: failed config seeding leaves no partial config and retry publishes the complete seed"
echo "OK: missing daemon config/token are securely seeded and the stable bin/current release layout is selected"
echo "OK: macOS install creates and atomically selects the expected release layout, including empty lib"

if TEST_DAEMON_CONSOLE_CAPABILITY=0 run_installer >"$tmp/missing-console-capability.out" 2>&1; then
  echo "expected a daemon image without console capability metadata to fail" >&2
  exit 1
fi
unset TEST_DAEMON_CONSOLE_CAPABILITY
grep -F "does not advertise console capability version 1" \
  "$tmp/missing-console-capability.out" >/dev/null
test "$(readlink "$home/.centurion/current")" = "releases/$revision"
echo "OK: install selection fails closed when the exact daemon image lacks console capability metadata"

if TEST_DAEMON_COMMAND_CATALOG_CAPABILITY=8 run_installer >"$tmp/stale-command-catalog-capability.out" 2>&1; then
  echo "expected a daemon image with stale command-catalog metadata to fail" >&2
  exit 1
fi
unset TEST_DAEMON_COMMAND_CATALOG_CAPABILITY
grep -F "does not advertise command catalog version 9" \
  "$tmp/stale-command-catalog-capability.out" >/dev/null
test "$(readlink "$home/.centurion/current")" = "releases/$revision"
echo "OK: install selection requires the complete daemon command catalog version"

# The diagnostic tag is mutable and therefore cannot be the authority for the
# capability check. Simulate a concurrent retag after the explicit tag/ID
# comparison: installation must inspect the already-recorded immutable ID.
: >"$docker_log"
TEST_SWAP_DAEMON_TAG_ON_CAPABILITY=1 run_installer >"$tmp/tag-swap.out"
unset TEST_SWAP_DAEMON_TAG_ON_CAPABILITY
grep -F "image inspect --format {{ index .Config.Labels \"io.centurion.capability.console\" }} $image_id" \
  "$docker_log" >/dev/null
grep -F "image inspect --format {{ index .Config.Labels \"io.centurion.capability.console.command-catalog\" }} $image_id" \
  "$docker_log" >/dev/null
test "$(awk -F= -v tag="centuriond:local-$revision" '$1 == tag { value=$2 } END { print value }' "$docker_state")" = \
  "$replacement_image_id"
# Restore the diagnostic fixture tag for the remaining installer cases.
printf '%s=%s\n' "centuriond:local-$revision" "$image_id" >>"$docker_state"
echo "OK: capability inspection remains bound to the recorded immutable image ID across a diagnostic-tag swap"

existing_home=$tmp/existing-home
mkdir "$existing_home"
chmod 0700 "$existing_home"
mkdir "$existing_home/.centurion"
chmod 0700 "$existing_home/.centurion"
printf '{"port": 49123}\n' >"$existing_home/.centurion/config"
printf '%064d\n' 7 >"$existing_home/.centurion/token"
chmod 0644 "$existing_home/.centurion/config"
chmod 0600 "$existing_home/.centurion/token"
existing_config_before=$(shasum -a 256 "$existing_home/.centurion/config")
existing_token_before=$(shasum -a 256 "$existing_home/.centurion/token")
TEST_HOME=$existing_home TEST_INSTALL_ROOT=$existing_home/.centurion run_installer >/dev/null
unset TEST_HOME TEST_INSTALL_ROOT
test "$(shasum -a 256 "$existing_home/.centurion/config")" = "$existing_config_before"
test "$(shasum -a 256 "$existing_home/.centurion/token")" = "$existing_token_before"
test -x "$existing_home/.centurion/current/bin/centurion"
echo "OK: installation adds runtime children to a valid pre-existing config/token tree without rewriting either file"

for malformed_kind in config token; do
  malformed_home=$tmp/malformed-$malformed_kind-home
  mkdir "$malformed_home"
  chmod 0700 "$malformed_home"
  mkdir "$malformed_home/.centurion"
  chmod 0700 "$malformed_home/.centurion"
  printf '{}\n' >"$malformed_home/.centurion/config"
  printf '%064d\n' 8 >"$malformed_home/.centurion/token"
  chmod 0600 "$malformed_home/.centurion/config" "$malformed_home/.centurion/token"
  if [ "$malformed_kind" = config ]; then
    printf '{"port": 49123, "port": 49124}\n' >"$malformed_home/.centurion/config"
  else
    printf 'not-a-token\n' >"$malformed_home/.centurion/token"
  fi
  docker_lines_before=$(wc -l <"$docker_log" | tr -d ' ')
  if TEST_HOME=$malformed_home TEST_INSTALL_ROOT=$malformed_home/.centurion \
      run_installer >"$tmp/malformed-$malformed_kind.out" 2>&1; then
    echo "expected malformed existing $malformed_kind to fail" >&2
    exit 1
  fi
  unset TEST_HOME TEST_INSTALL_ROOT
  test ! -e "$malformed_home/.centurion/current"
  test ! -d "$malformed_home/.centurion/releases/$revision"
  test "$(wc -l <"$docker_log" | tr -d ' ')" = "$docker_lines_before"
done
grep -F 'duplicate "port" keys are ambiguous' "$tmp/malformed-config.out" >/dev/null
grep -F 'must contain exactly 64 lowercase hexadecimal characters' \
  "$tmp/malformed-token.out" >/dev/null
echo "OK: malformed existing daemon config/token fail before image build or release selection"

for json_constant in NaN Infinity -Infinity; do
  constant_slug=$(printf '%s' "$json_constant" | sed 's/^-\(.*\)$/negative-\1/' | tr '[:upper:]' '[:lower:]')
  malformed_home=$tmp/non-json-$constant_slug-home
  mkdir "$malformed_home"
  chmod 0700 "$malformed_home"
  mkdir "$malformed_home/.centurion"
  chmod 0700 "$malformed_home/.centurion"
  printf '{"ignored":{"constant":%s}}\n' "$json_constant" \
    >"$malformed_home/.centurion/config"
  printf '%064d\n' 9 >"$malformed_home/.centurion/token"
  chmod 0600 "$malformed_home/.centurion/config" "$malformed_home/.centurion/token"
  docker_lines_before=$(wc -l <"$docker_log" | tr -d ' ')
  if TEST_HOME=$malformed_home TEST_INSTALL_ROOT=$malformed_home/.centurion \
      run_installer >"$tmp/non-json-$constant_slug.out" 2>&1; then
    echo "expected non-JSON constant $json_constant in ignored config data to fail" >&2
    exit 1
  fi
  unset TEST_HOME TEST_INSTALL_ROOT
  grep -F "non-standard numeric constant $json_constant is not valid JSON" \
    "$tmp/non-json-$constant_slug.out" >/dev/null
  test "$(wc -l <"$docker_log" | tr -d ' ')" = "$docker_lines_before"
  test ! -e "$malformed_home/.centurion/current"
  test ! -d "$malformed_home/.centurion/releases/$revision"
done
echo "OK: NaN and positive/negative infinity in ignored config fields fail before image build or release selection"

printf 'operator config\n' >"$home/.centurion/cli-proxy-api/config.yaml"
printf 'credential sentinel\n' >"$home/.centurion/cli-proxy-api/auth/provider.json"
chmod 0600 "$home/.centurion/cli-proxy-api/config.yaml" "$home/.centurion/cli-proxy-api/auth/provider.json"
before=$(shasum -a 256 "$home/.centurion/cli-proxy-api/auth/provider.json")
run_installer >/dev/null
after=$(shasum -a 256 "$home/.centurion/cli-proxy-api/auth/provider.json")
test "$before" = "$after"
test "$(cat "$home/.centurion/cli-proxy-api/config.yaml")" = "operator config"
echo "OK: same-revision reinstall reuses the release and preserves config and authentication"

printf '\n# tampered\n' >>"$release/compose.yaml"
if run_installer >"$tmp/digest.out" 2>&1; then
  echo "expected a modified immutable release asset to fail verification" >&2
  exit 1
fi
grep -F "compose.yaml does not match its recorded digest" "$tmp/digest.out" >/dev/null
cp "$fixture/packaging/installed/compose.yaml" "$release/compose.yaml"
run_installer >/dev/null
cp "$release/release.json" "$tmp/release.json"
printf ' ' >>"$release/release.json"
if run_installer >"$tmp/metadata-digest.out" 2>&1; then
  echo "expected modified release metadata to fail digest verification" >&2
  exit 1
fi
grep -F "release.json does not match its recorded digest" "$tmp/metadata-digest.out" >/dev/null
cp "$tmp/release.json" "$release/release.json"
run_installer >/dev/null
echo "OK: reuse verifies comprehensive release digests, including metadata and Compose assets"

mkdir "$release/extra"
if run_installer >"$tmp/extra-directory.out" 2>&1; then
  echo "expected an extra release directory to fail topology verification" >&2
  exit 1
fi
grep -F "does not describe the exact release directory topology" "$tmp/extra-directory.out" >/dev/null
rmdir "$release/extra"
rmdir "$release/lib"
if run_installer >"$tmp/missing-directory.out" 2>&1; then
  echo "expected a missing empty lib directory to fail topology verification" >&2
  exit 1
fi
grep -F "does not describe the exact release directory topology" "$tmp/missing-directory.out" >/dev/null
mkdir "$release/lib"
chmod 0755 "$release/lib"
run_installer >/dev/null
echo "OK: reuse rejects extra directories and a missing required empty lib directory"

next_revision=123456789abcdef0123456789abcdef012345678
: >"$docker_log"
if TEST_REVISION=$next_revision TEST_CMAKE_FAIL=1 run_installer >"$tmp/interrupted.out" 2>&1; then
  echo "expected a failed upgrade build to fail" >&2
  exit 1
fi
test "$(readlink "$home/.centurion/current")" = "releases/$revision"
test ! -e "$home/.centurion/releases/$next_revision"
if grep -q "^centuriond:local-$next_revision=" "$docker_state"; then
  echo "failed upgrade stranded its newly claimed immutable tag" >&2
  exit 1
fi
grep -F "image rm centuriond:local-$next_revision" "$docker_log" >/dev/null
grep -F "image rm centuriond:install-$next_revision-" "$docker_log" >/dev/null
TEST_REVISION=$next_revision TEST_CMAKE_FAIL=0 run_installer >/dev/null
test "$(readlink "$home/.centurion/current")" = "releases/$next_revision"
echo "OK: a failed pre-publication upgrade releases its tag and an immediate retry succeeds"
rm -f "$home/.centurion/current"
ln -s "releases/$revision" "$home/.centurion/current"
TEST_REVISION=$revision
TEST_CMAKE_FAIL=0

bad_id=sha256:bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb
preexisting_revision=23456789abcdef0123456789abcdef0123456789
preexisting_home=$tmp/preexisting-temp-home
mkdir "$preexisting_home"
chmod 0700 "$preexisting_home"
: >"$docker_log"
if TEST_HOME=$preexisting_home TEST_INSTALL_ROOT=$preexisting_home/.centurion \
    TEST_REVISION=$preexisting_revision TEST_PREEXIST_TEMP_ID=$bad_id \
    run_installer >"$tmp/preexisting-temp.out" 2>&1; then
  echo "expected a pre-existing temporary daemon tag to fail closed" >&2
  exit 1
fi
unset TEST_HOME TEST_INSTALL_ROOT TEST_REVISION TEST_PREEXIST_TEMP_ID
grep -F "refusing to replace pre-existing temporary daemon tag" \
  "$tmp/preexisting-temp.out" >/dev/null
grep -F "image inspect centuriond:install-$preexisting_revision-" "$docker_log" >/dev/null
if grep -E "^(build |image (tag|rm) |run )" "$docker_log" >/dev/null; then
  echo "pre-existing temporary daemon tag was built over, tagged, run, or removed" >&2
  exit 1
fi
test ! -e "$preexisting_home/.centurion/current"
test ! -d "$preexisting_home/.centurion/releases/$preexisting_revision"

interrupt_revision=3456789abcdef0123456789abcdef0123456789a
interrupt_home=$tmp/interrupted-temp-home
mkdir "$interrupt_home"
chmod 0700 "$interrupt_home"
interrupt_block=$tmp/cmake-interrupt-block
: >"$docker_state"
: >"$docker_log"
TEST_HOME=$interrupt_home TEST_INSTALL_ROOT=$interrupt_home/.centurion \
  TEST_REVISION=$interrupt_revision TEST_CMAKE_BLOCK_DIR=$interrupt_block \
  run_installer >"$tmp/term-interrupted.out" 2>&1 &
interrupt_pid=$!
while [ ! -e "$interrupt_block/ready" ]; do
  kill -0 "$interrupt_pid" 2>/dev/null || { cat "$tmp/term-interrupted.out" >&2; exit 1; }
  sleep 0.05
done
interrupt_owner_pid=$(python3 - "$interrupt_home/.centurion/.install.lock" <<'PY'
import json
import pathlib
import sys
print(json.loads(pathlib.Path(sys.argv[1]).read_text())["pid"])
PY
)
kill -TERM "$interrupt_owner_pid"
: >"$interrupt_block/continue"
set +e
wait "$interrupt_pid"
interrupt_status=$?
set -e
test "$interrupt_status" = 143
unset TEST_HOME TEST_INSTALL_ROOT TEST_REVISION TEST_CMAKE_BLOCK_DIR
test ! -e "$interrupt_home/.centurion/current"
test ! -d "$interrupt_home/.centurion/releases/$interrupt_revision"
if grep -Eq "^centuriond:(local|install)-$interrupt_revision" "$docker_state"; then
  echo "interrupted upgrade stranded a transaction-owned daemon tag" >&2
  exit 1
fi
grep -F "image rm centuriond:local-$interrupt_revision" "$docker_log" >/dev/null
grep -F "image rm centuriond:install-$interrupt_revision-" "$docker_log" >/dev/null

echo "centuriond:local-$revision=$bad_id" >>"$docker_state"
if run_installer >"$tmp/mismatch.out" 2>&1; then
  echo "expected an immutable daemon-tag mismatch to fail" >&2
  exit 1
fi
grep -F "not the installed release image" "$tmp/mismatch.out" >/dev/null
echo "OK: reinstall fails closed when the daemon tag no longer names the recorded image"

rm -rf "$home/.centurion"
: >"$docker_state"
TEST_UNAME=Linux run_installer >/dev/null
test -x "$home/.centurion/releases/$revision/bin/centurion"
test -f "$home/.centurion/releases/$revision/lib/libc++.so.1"
test ! -L "$home/.centurion/releases/$revision/lib/libc++.so.1"
test -f "$cli_invoked"
python3 - "$home/.centurion/releases/$revision/release-digests.json" <<'PY'
import json
import pathlib
import sys

assets = json.loads(pathlib.Path(sys.argv[1]).read_text())["assets"]
assert "lib/libc++.so.1" in assets
assert "bin/centurion" in assets
PY
echo "OK: Linux install exports the CLI with ordinary pinned runtime-library files"

set +e
TEST_CLI_INVOKED=$cli_invoked \
  "$home/.centurion/releases/$revision/bin/centurion" --help >/dev/null 2>&1
manual_cli_status=$?
set -e
test "$manual_cli_status" = 0
echo "OK: installed Linux CLI executes from bin with its sibling release lib directory"

for malformed_target in 'releases/.' 'releases/..'; do
  rm -f "$home/.centurion/current"
  ln -s "$malformed_target" "$home/.centurion/current"
  if TEST_UNAME=Linux run_installer >"$tmp/current.out" 2>&1; then
    echo "expected malformed current target $malformed_target to fail" >&2
    exit 1
  fi
  grep -F "must point directly to a revision child of releases" "$tmp/current.out" >/dev/null
done
rm -f "$home/.centurion/current"
ln -s "releases/$revision" "$home/.centurion/current"
echo "OK: installer rejects current pointers to releases/. and releases/.."

chmod 0750 "$home/.centurion/cli-proxy-api/logs"
if TEST_UNAME=Linux run_installer >"$tmp/mode.out" 2>&1; then
  echo "expected a non-0700 protected directory to fail" >&2
  exit 1
fi
grep -F "must have mode 0700" "$tmp/mode.out" >/dev/null
chmod 0700 "$home/.centurion/cli-proxy-api/logs"
echo "OK: installer requires exact 0700 on protected roots and state directories"

rm -rf "$home/.centurion"
: >"$docker_state"
block=$tmp/docker-block
TEST_DOCKER_BLOCK_DIR=$block run_installer >"$tmp/first-install.out" 2>&1 &
first_pid=$!
while [ ! -e "$block/ready" ]; do
  kill -0 "$first_pid" 2>/dev/null || { cat "$tmp/first-install.out" >&2; exit 1; }
  sleep 0.05
done
if run_installer >"$tmp/concurrent.out" 2>&1; then
  echo "expected a concurrent installer to fail without clobbering publication" >&2
  exit 1
fi
grep -F "another Centurion installation is already in progress" "$tmp/concurrent.out" >/dev/null
: >"$block/continue"
wait "$first_pid"
test "$(readlink "$home/.centurion/current")" = "releases/$revision"
echo "OK: installer serializes concurrent release publication"

rm -rf "$home/.centurion"
: >"$docker_state"
reenter_result=$tmp/reenter-result
TEST_DOCKER_REENTER_RESULT=$reenter_result run_installer >/dev/null
test "$(cat "$reenter_result")" = 64
grep -F "another Centurion installation is already in progress" "$reenter_result.out" >/dev/null
test "$(readlink "$home/.centurion/current")" = "releases/$revision"
echo "OK: an installer descendant cannot reuse inherited lock state to enter the transaction concurrently"

rm -rf "$home/.centurion"
: >"$docker_state"
crash_block=$tmp/docker-crash-block
TEST_DOCKER_BLOCK_DIR=$crash_block run_installer >"$tmp/crashed-install.out" 2>&1 &
crashed_pid=$!
while [ ! -e "$crash_block/ready" ]; do
  kill -0 "$crashed_pid" 2>/dev/null || { cat "$tmp/crashed-install.out" >&2; exit 1; }
  sleep 0.05
done
owner_pid=$(python3 - "$home/.centurion/.install.lock" <<'PY'
import json
import pathlib
import sys
print(json.loads(pathlib.Path(sys.argv[1]).read_text())["pid"])
PY
)
kill -9 "$owner_pid"
: >"$crash_block/continue"
wait "$crashed_pid" 2>/dev/null || :
test -f "$home/.centurion/.install.lock"
# The killed shell's in-flight fake Docker child inherited the lock descriptor;
# wait for that child to observe the release signal and exit before retrying.
python3 - "$home/.centurion/.install.lock" <<'PY'
import fcntl
import os
import sys
import time

descriptor = os.open(sys.argv[1], os.O_RDWR | getattr(os, "O_NOFOLLOW", 0))
for _ in range(200):
    try:
        fcntl.flock(descriptor, fcntl.LOCK_EX | fcntl.LOCK_NB)
        break
    except BlockingIOError:
        time.sleep(0.01)
else:
    raise SystemExit("crashed install descendants did not release the installation lock")
os.close(descriptor)
PY
test ! -e "$home/.centurion/current"
test ! -e "$home/.centurion/releases/$revision"
run_installer >/dev/null
test -f "$home/.centurion/.install.lock"
test "$(readlink "$home/.centurion/current")" = "releases/$revision"
echo "OK: installer recovers a SIGKILL-stale persistent lock without manual cleanup"

rm -rf "$home/.centurion"
: >"$docker_state"
mkdir -p "$home/.centurion"
chmod 0700 "$home/.centurion"
printf '{"schema":1,"pid":999999,"identity":"stale","token":"stale"}\n' \
  >"$home/.centurion/.install.lock"
chmod 0600 "$home/.centurion/.install.lock"
stale_race=$tmp/stale-race
stale_block=$tmp/stale-race-block
mkdir "$stale_race"
TEST_PYTHONPATH=$test_python TEST_STALE_RACE_DIR=$stale_race \
  TEST_STALE_RACE_ROLE=fast TEST_DOCKER_BLOCK_DIR=$stale_block \
  run_installer >"$tmp/stale-fast.out" 2>&1 &
stale_fast_pid=$!
TEST_PYTHONPATH=$test_python TEST_STALE_RACE_DIR=$stale_race \
  TEST_STALE_RACE_ROLE=slow TEST_DOCKER_BLOCK_DIR=$stale_block \
  run_installer >"$tmp/stale-slow.out" 2>&1 &
stale_slow_pid=$!
while [ ! -e "$stale_block/ready" ]; do
  kill -0 "$stale_fast_pid" 2>/dev/null || kill -0 "$stale_slow_pid" 2>/dev/null || {
    cat "$tmp/stale-fast.out" "$tmp/stale-slow.out" >&2
    exit 1
  }
  sleep 0.05
done
stale_wait=0
while ! grep -F "another Centurion installation is already in progress" \
    "$tmp/stale-fast.out" "$tmp/stale-slow.out" >/dev/null 2>&1; do
  stale_wait=$((stale_wait + 1))
  if [ "$stale_wait" -ge 40 ]; then
    echo "two stale-lock contenders both entered the installation transaction" >&2
    : >"$stale_block/continue"
    wait "$stale_fast_pid" 2>/dev/null || :
    wait "$stale_slow_pid" 2>/dev/null || :
    exit 1
  fi
  sleep 0.05
done
: >"$stale_block/continue"
set +e
wait "$stale_fast_pid"
stale_fast_status=$?
wait "$stale_slow_pid"
stale_slow_status=$?
set -e
case $stale_fast_status:$stale_slow_status in
  0:64|64:0) ;;
  *)
    cat "$tmp/stale-fast.out" "$tmp/stale-slow.out" >&2
    echo "expected exactly one stale-lock contender to complete (statuses $stale_fast_status:$stale_slow_status)" >&2
    exit 1
    ;;
esac
test -f "$home/.centurion/.install.lock"
test "$(readlink "$home/.centurion/current")" = "releases/$revision"
echo "OK: two contenders on a stale persistent lock serialize without deleting the live winner"

rm -rf "$home/.centurion"
mkdir -p "$home/.centurion/cli-proxy-api"
chmod 0700 "$home/.centurion" "$home/.centurion/cli-proxy-api"
ln -s "$tmp" "$home/.centurion/cli-proxy-api/auth"
if run_installer >"$tmp/symlink.out" 2>&1; then
  echo "expected a symlinked authentication directory to fail" >&2
  exit 1
fi
grep -F "must be a real directory" "$tmp/symlink.out" >/dev/null
echo "OK: installer rejects a symlink at the persistent authentication boundary"

rm -rf "$home/.centurion"
mkdir "$tmp/override parent"
TEST_INSTALL_ROOT="$tmp/override parent/centurion install" run_installer >/dev/null
test "$(readlink "$tmp/override parent/centurion install/current")" = "releases/$revision"
echo "OK: installer supports an absolute override whose existing ancestors contain spaces"

mkdir -p "$tmp/ancestor-real/install-parent"
ln -s "$tmp/ancestor-real" "$tmp/ancestor-link"
if TEST_INSTALL_ROOT="$tmp/ancestor-link/install-parent/centurion" run_installer >"$tmp/ancestor-symlink.out" 2>&1; then
  echo "expected a symlinked installation-root ancestor to fail" >&2
  exit 1
fi
grep -F "must be a real directory, not a symlink or special filesystem entry" "$tmp/ancestor-symlink.out" >/dev/null
echo "OK: installer rejects symlink traversal in an existing override ancestor"

grep -F -- "--build-arg 'CENTURION_CLI_RPATH=\$ORIGIN/../lib'" "$repo_root/scripts/install.sh" >/dev/null
grep -F -- 'CENTURION_CLI_RPATH:-\$ORIGIN/lib' "$repo_root/docker/centuriond.Dockerfile" >/dev/null
echo "OK: Linux CLI build runpath matches the installed bin/../lib layout"

echo "All 24 installer checks passed"
