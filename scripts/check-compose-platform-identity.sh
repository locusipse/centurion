#!/bin/sh
set -eu

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
repo_root=$(CDPATH= cd -- "$script_dir/.." && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT HUP INT TERM
fake_bin=$tmp/bin
mkdir -p "$fake_bin" "$tmp/home"

cat >"$fake_bin/uname" <<'EOF'
#!/bin/sh
printf '%s\n' "$FAKE_UNAME"
EOF
cat >"$fake_bin/id" <<'EOF'
#!/bin/sh
case $1 in
  -u) printf '%s\n' "${FAKE_UID:-1234}" ;;
  -g) printf '%s\n' "${FAKE_GID:-5678}" ;;
  *) exit 2 ;;
esac
EOF
cat >"$fake_bin/docker" <<'EOF'
#!/bin/sh
[ -z "${DOCKER_MARKER:-}" ] || : >"$DOCKER_MARKER"
printf 'platform=%s uid=%s gid=%s port=%s args=%s\n' \
  "$CENTURION_HOST_PLATFORM" "$CENTURION_HOST_UID" "$CENTURION_HOST_GID" "$CENTURION_PUBLISHED_PORT" "$*"
EOF
chmod +x "$fake_bin/uname" "$fake_bin/id" "$fake_bin/docker"

linux=$(HOME=$tmp/home PATH=$fake_bin:$PATH FAKE_UNAME=Linux \
  FAKE_UID=1234 FAKE_GID=5678 "$repo_root/scripts/compose.sh" config)
case $linux in
  *"platform=linux uid=1234 gid=5678 port=47932"*"args=compose"*"config") ;;
  *) echo "MISMATCH: Linux launcher output: $linux" >&2; exit 1 ;;
esac
echo "OK: Linux launcher maps invoking uid=1234 gid=5678"

darwin=$(HOME=$tmp/home PATH=$fake_bin:$PATH FAKE_UNAME=Darwin \
  FAKE_UID=501 FAKE_GID=20 "$repo_root/scripts/compose.sh" config)
case $darwin in
  *"platform=darwin uid=1000 gid=1000 port=47932"*"args=compose"*"config") ;;
  *) echo "MISMATCH: macOS launcher output: $darwin" >&2; exit 1 ;;
esac
echo "OK: macOS launcher uses fixed unprivileged uid=1000 gid=1000"

if HOME=$tmp/home PATH=$fake_bin:$PATH FAKE_UNAME=Linux FAKE_UID=0 FAKE_GID=0 \
    "$repo_root/scripts/compose.sh" config >"$tmp/root.out" 2>&1; then
  echo "MISMATCH: root Linux launcher unexpectedly succeeded" >&2
  exit 1
fi
grep -q 'must be launched by a non-root Linux user' "$tmp/root.out"
echo "OK: Linux root launch fails clearly"

mkdir "$tmp/symlink-target"
chmod 0755 "$tmp/symlink-target"
mkdir "$tmp/symlink-home"
ln -s "$tmp/symlink-target" "$tmp/symlink-home/.centurion"
if HOME=$tmp/symlink-home PATH=$fake_bin:$PATH FAKE_UNAME=Linux \
    FAKE_UID=1234 FAKE_GID=5678 DOCKER_MARKER=$tmp/symlink-docker \
    "$repo_root/scripts/compose.sh" config >"$tmp/symlink.out" 2>&1; then
  echo "MISMATCH: symlinked config directory unexpectedly succeeded" >&2
  exit 1
fi
grep -q 'must be a real directory, not a symlink' "$tmp/symlink.out"
[ "$(stat -f '%Lp' "$tmp/symlink-target" 2>/dev/null || stat -c '%a' "$tmp/symlink-target")" = 755 ] || {
  echo "MISMATCH: launcher changed the symlink target mode" >&2
  exit 1
}
[ ! -e "$tmp/symlink-docker" ] || {
  echo "MISMATCH: launcher invoked Docker for a symlinked config directory" >&2
  exit 1
}
echo "OK: config-directory symlink is rejected without chmod of its target or Docker invocation"

mkdir "$tmp/file-home"
: >"$tmp/file-home/.centurion"
if HOME=$tmp/file-home PATH=$fake_bin:$PATH FAKE_UNAME=Linux \
    FAKE_UID=1234 FAKE_GID=5678 DOCKER_MARKER=$tmp/file-docker \
    "$repo_root/scripts/compose.sh" config >"$tmp/file.out" 2>&1; then
  echo "MISMATCH: non-directory config path unexpectedly succeeded" >&2
  exit 1
fi
grep -q 'must be a directory, not a file or special filesystem entry' "$tmp/file.out"
[ ! -e "$tmp/file-docker" ] || {
  echo "MISMATCH: launcher invoked Docker for a non-directory config path" >&2
  exit 1
}
echo "OK: non-directory config path is rejected before Docker invocation"

printf '{"port": 49123}\n' >"$tmp/home/.centurion/config"
configured=$(HOME=$tmp/home PATH=$fake_bin:$PATH FAKE_UNAME=Linux \
  FAKE_UID=1234 FAKE_GID=5678 "$repo_root/scripts/compose.sh" config)
case $configured in
  *"platform=linux uid=1234 gid=5678 port=49123"*"args=compose"*"config") ;;
  *) echo "MISMATCH: config-file port launcher output: $configured" >&2; exit 1 ;;
esac
echo "OK: launcher resolves a valid config-file port for Compose and centuriond"

configured_env=$(HOME=$tmp/home PATH=$fake_bin:$PATH FAKE_UNAME=Linux \
  FAKE_UID=1234 FAKE_GID=5678 CENTURION_PORT=49234 "$repo_root/scripts/compose.sh" config)
case $configured_env in
  *"platform=linux uid=1234 gid=5678 port=49234"*"args=compose"*"config") ;;
  *) echo "MISMATCH: environment port launcher output: $configured_env" >&2; exit 1 ;;
esac
echo "OK: environment port overrides the config-file port"

printf '{"port": 49123, "port": 49124}\n' >"$tmp/home/.centurion/config"
if HOME=$tmp/home PATH=$fake_bin:$PATH FAKE_UNAME=Linux \
    FAKE_UID=1234 FAKE_GID=5678 DOCKER_MARKER=$tmp/duplicate-docker \
    "$repo_root/scripts/compose.sh" config >"$tmp/duplicate.out" 2>&1; then
  echo "MISMATCH: duplicate config-file port unexpectedly succeeded" >&2
  exit 1
fi
grep -q 'duplicate "port" keys are ambiguous' "$tmp/duplicate.out"
[ ! -e "$tmp/duplicate-docker" ] || {
  echo "MISMATCH: launcher invoked Docker for an ambiguous config file" >&2
  exit 1
}
echo "OK: ambiguous duplicate config ports fail before Docker invocation"
