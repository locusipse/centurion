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
[ -z "${TEST_DOCKER_LOG:-}" ] || printf '%s\n' "$*" >>"$TEST_DOCKER_LOG"
case "$*" in
  *" ps --all --quiet centurion-cli-proxy-api")
    [ "${TEST_AUTH_PS_FAIL:-0}" = 0 ] || exit 41
    if [ "${TEST_AUTH_PRECREATE_SIGNAL:-0}" = 1 ]; then
      launcher_pid=$(ps -o ppid= -p "$PPID" | tr -d ' ')
      kill -TERM "$launcher_pid"
    fi
    [ "${TEST_PROXY_EXISTS:-0}" = 1 ] && echo fixture-proxy || : ;;
  *" ps --quiet centurion-cli-proxy-api")
    [ "${TEST_AUTH_RUNNING_PS_FAIL:-0}" = 0 ] || exit 42
    [ "${TEST_PROXY_RUNNING:-0}" = 1 ] && echo fixture-proxy || : ;;
  "inspect --format {{.Id}} centurion-dev-centurion-cli-proxy-api-1")
    if [ "${TEST_AUTH_RECONCILE_UNCERTAIN:-0}" = 1 ] &&
       [ -s "${TEST_AUTH_STATE:-/nonexistent}" ]; then exit 41
    elif [ "${TEST_FOREIGN_COLLISION:-0}" = 1 ]; then echo fixture-foreign
    elif [ -s "${TEST_AUTH_STATE:-/nonexistent}" ]; then echo fixture-auth
    elif [ "${TEST_PROXY_EXISTS:-0}" = 1 ]; then echo fixture-proxy
    else exit 1; fi ;;
  "ps --all --quiet --filter name=^/centurion-dev-centurion-cli-proxy-api-1$")
    [ "${TEST_AUTH_RECONCILE_UNCERTAIN:-0}" = 0 ] || exit 41
    [ -s "${TEST_AUTH_STATE:-/nonexistent}" ] && echo fixture-auth || : ;;
  "inspect --format "*" fixture-proxy")
    if [ "${TEST_BAD_PROXY_LABEL:-0}" = 1 ]; then
      echo 'fixture-proxy foreign centurion-cli-proxy-api False '
    elif case $* in *'{{with index .Config.Labels "io.centurion.auth.nonce"}}'*) true ;; *) false ;; esac; then
      echo 'fixture-proxy centurion-dev centurion-cli-proxy-api False '
    else
      echo 'fixture-proxy centurion-dev centurion-cli-proxy-api False <no value>'
    fi ;;
  "inspect --format "*" fixture-auth")
    nonce=$(cat "${TEST_AUTH_STATE:?}")
    echo "fixture-auth centurion-dev centurion-cli-proxy-api True $nonce" ;;
  *" run --detach --no-deps "*)
    previous=
    nonce=
    for argument in "$@"; do
      case $previous in --label) nonce=${argument#io.centurion.auth.nonce=} ;; esac
      previous=$argument
    done
    printf '%s\n' "$nonce" >"${TEST_AUTH_STATE:?}"
    if [ -n "${TEST_AUTH_RUN_PAUSE:-}" ]; then
      launcher_pid=$(ps -o ppid= -p "$PPID" | tr -d ' ')
      printf '%s\n' "$launcher_pid" >"$TEST_AUTH_RUN_PAUSE.pid"
      : >"$TEST_AUTH_RUN_PAUSE.ready"
      while [ ! -e "$TEST_AUTH_RUN_PAUSE.release" ]; do sleep 0.01; done
      exit 143
    fi
    [ "${TEST_AUTH_CREATE_FAIL:-0}" = 0 ] || exit 42
    echo fixture-auth ;;
  "logs --follow fixture-auth")
    [ "${TEST_AUTH_SIGNAL:-0}" = 0 ] || kill -TERM "$PPID"
    echo "http://localhost:1455/auth/callback" ;;
  "wait fixture-auth") echo "${TEST_AUTH_EXIT:-0}" ;;
  "rm --force fixture-auth") rm -f "${TEST_AUTH_STATE:?}" ;;
  "rm --force fixture-foreign") echo 'foreign container removal attempted' >&2; exit 99 ;;
  *)
    printf 'platform=%s uid=%s gid=%s port=%s proxy=%s args=%s\n' \
      "$CENTURION_HOST_PLATFORM" "$CENTURION_HOST_UID" "$CENTURION_HOST_GID" \
      "$CENTURION_PUBLISHED_PORT" "$CLIPROXYAPI_PORT" "$*" ;;
esac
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

proxy_override=$(HOME=$tmp/home PATH=$fake_bin:$PATH FAKE_UNAME=Linux \
  FAKE_UID=1234 FAKE_GID=5678 CLIPROXYAPI_PORT=28317 \
  "$repo_root/scripts/compose.sh" config)
case $proxy_override in
  *"proxy=28317"*"args=compose"*"config") ;;
  *) echo "MISMATCH: proxy port launcher output: $proxy_override" >&2; exit 1 ;;
esac
echo "OK: launcher propagates an explicit CLIProxyAPI API port"

auth_output=$(HOME=$tmp/home PATH=$fake_bin:$PATH FAKE_UNAME=Linux \
  FAKE_UID=1234 FAKE_GID=5678 TEST_AUTH_STATE=$tmp/auth-state \
  "$repo_root/scripts/compose.sh" auth codex)
case $auth_output in
  *"http://localhost:1455/auth/callback") ;;
  *) echo "MISMATCH: development auth lifecycle output: $auth_output" >&2; exit 1 ;;
esac
[ ! -e "$tmp/home/.centurion/.cli-proxy-api-auth.lock" ] || {
  echo "MISMATCH: development auth lifecycle left its lock behind" >&2
  exit 1
}
echo "OK: development auth uses a one-shot provider-fixed callback and releases its lifecycle lock"

if HOME=$tmp/home PATH=$fake_bin:$PATH FAKE_UNAME=Linux FAKE_UID=1234 FAKE_GID=5678 \
    TEST_AUTH_STATE=$tmp/auth-state TEST_AUTH_PS_FAIL=1 \
    "$repo_root/scripts/compose.sh" auth codex >"$tmp/auth-ps-failure.out" 2>&1; then
  echo "MISMATCH: failed development auth discovery unexpectedly succeeded" >&2
  exit 1
fi
[ ! -e "$tmp/auth-state" ]
[ ! -e "$tmp/home/.centurion/.cli-proxy-api-auth.lock" ]
echo "OK: development auth releases its lock when pre-creation Compose discovery fails"

: >"$tmp/auth-running-ps.log"
if HOME=$tmp/home PATH=$fake_bin:$PATH FAKE_UNAME=Linux FAKE_UID=1234 FAKE_GID=5678 \
    TEST_AUTH_STATE=$tmp/auth-state TEST_PROXY_EXISTS=1 TEST_PROXY_RUNNING=1 \
    TEST_AUTH_RUNNING_PS_FAIL=1 TEST_DOCKER_LOG=$tmp/auth-running-ps.log \
    "$repo_root/scripts/compose.sh" auth codex >"$tmp/auth-running-ps-failure.out" 2>&1; then
  echo "MISMATCH: failed development running-state discovery unexpectedly authenticated" >&2
  exit 1
fi
grep -q 'could not determine whether the canonical CLIProxyAPI container is running' \
  "$tmp/auth-running-ps-failure.out"
[ ! -e "$tmp/auth-state" ]
[ ! -e "$tmp/home/.centurion/.cli-proxy-api-auth.lock" ]
if grep -E ' (stop|rm|run|create|start) centurion-cli-proxy-api' \
    "$tmp/auth-running-ps.log" >/dev/null; then
  echo "MISMATCH: failed development running-state discovery mutated the proxy" >&2
  exit 1
fi
echo "OK: development auth fails closed when canonical proxy running-state discovery fails"

auth_precreate_signal_status=0
HOME=$tmp/home PATH=$fake_bin:$PATH FAKE_UNAME=Linux FAKE_UID=1234 FAKE_GID=5678 \
  TEST_AUTH_STATE=$tmp/auth-state TEST_AUTH_PRECREATE_SIGNAL=1 \
  "$repo_root/scripts/compose.sh" auth codex >"$tmp/auth-precreate-signal.out" 2>&1 ||
  auth_precreate_signal_status=$?
[ "$auth_precreate_signal_status" = 143 ] || {
  echo "MISMATCH: development pre-creation signal exit was $auth_precreate_signal_status, expected 143" >&2
  exit 1
}
[ ! -e "$tmp/auth-state" ]
[ ! -e "$tmp/home/.centurion/.cli-proxy-api-auth.lock" ]
echo "OK: development auth releases its lock on a handled pre-creation signal"

if HOME=$tmp/home PATH=$fake_bin:$PATH FAKE_UNAME=Linux FAKE_UID=1234 FAKE_GID=5678 \
    TEST_AUTH_STATE=$tmp/auth-state TEST_FOREIGN_COLLISION=1 \
    "$repo_root/scripts/compose.sh" auth codex >"$tmp/foreign-auth.out" 2>&1; then
  echo "MISMATCH: foreign predictable-name collision unexpectedly authenticated" >&2
  exit 1
fi
grep -q 'already owned by an unrelated container' "$tmp/foreign-auth.out"
[ ! -e "$tmp/auth-state" ]
echo "OK: development auth rejects a foreign predictable-name collision without removing it"

if HOME=$tmp/home PATH=$fake_bin:$PATH FAKE_UNAME=Linux FAKE_UID=1234 FAKE_GID=5678 \
    TEST_AUTH_STATE=$tmp/auth-state TEST_PROXY_EXISTS=1 TEST_BAD_PROXY_LABEL=1 \
    "$repo_root/scripts/compose.sh" auth codex >"$tmp/foreign-owner.out" 2>&1; then
  echo "MISMATCH: foreign canonical ownership labels unexpectedly authenticated" >&2
  exit 1
fi
grep -q 'canonical CLIProxyAPI ownership labels do not match' "$tmp/foreign-owner.out"
[ ! -e "$tmp/auth-state" ]
echo "OK: development auth rejects mismatched canonical Compose ownership"

if HOME=$tmp/home PATH=$fake_bin:$PATH FAKE_UNAME=Linux FAKE_UID=1234 FAKE_GID=5678 \
    TEST_AUTH_STATE=$tmp/auth-state TEST_AUTH_CREATE_FAIL=1 \
    "$repo_root/scripts/compose.sh" auth codex >"$tmp/partial-auth.out" 2>&1; then
  echo "MISMATCH: partial one-shot creation unexpectedly authenticated" >&2
  exit 1
fi
[ ! -e "$tmp/auth-state" ]
[ ! -e "$tmp/home/.centurion/.cli-proxy-api-auth.lock" ]
echo "OK: development auth safely adopts and removes its labeled partial creation"

if HOME=$tmp/home PATH=$fake_bin:$PATH FAKE_UNAME=Linux FAKE_UID=1234 FAKE_GID=5678 \
    TEST_AUTH_STATE=$tmp/auth-state CLIPROXYAPI_IMAGE=example.invalid/unproven:latest \
    "$repo_root/scripts/compose.sh" auth codex >"$tmp/auth-image.out" 2>&1; then
  echo "MISMATCH: unproven auth image override unexpectedly authenticated" >&2
  exit 1
fi
grep -q 'auth requires the callback-proven image eceasy/cli-proxy-api:v7.2.65' "$tmp/auth-image.out"
echo "OK: development auth rejects an image whose callback behavior is unproven"

: >"$tmp/auth-run-signal.log"
auth_run_signal_status=0
(
  while [ ! -e "$tmp/auth-run-signal.ready" ]; do sleep 0.01; done
  kill -TERM "$(sed -n '1p' "$tmp/auth-run-signal.pid")"
  : >"$tmp/auth-run-signal.release"
) &
auth_run_signal_driver=$!
HOME=$tmp/home PATH=$fake_bin:$PATH FAKE_UNAME=Linux FAKE_UID=1234 FAKE_GID=5678 \
  TEST_AUTH_STATE=$tmp/auth-state TEST_DOCKER_LOG=$tmp/auth-run-signal.log \
  TEST_PROXY_EXISTS=1 TEST_PROXY_RUNNING=1 TEST_AUTH_RUN_PAUSE=$tmp/auth-run-signal \
  "$repo_root/scripts/compose.sh" auth codex >"$tmp/auth-run-signal.out" 2>&1 ||
  auth_run_signal_status=$?
wait "$auth_run_signal_driver"
[ "$auth_run_signal_status" = 143 ] || {
  echo "MISMATCH: development post-create signal exit was $auth_run_signal_status, expected 143" >&2
  exit 1
}
[ ! -e "$tmp/auth-state" ]
[ ! -e "$tmp/home/.centurion/.cli-proxy-api-auth.lock" ]
grep -F 'rm --force fixture-auth' "$tmp/auth-run-signal.log" >/dev/null
grep -F 'create centurion-cli-proxy-api' "$tmp/auth-run-signal.log" >/dev/null
grep -F 'start centurion-cli-proxy-api' "$tmp/auth-run-signal.log" >/dev/null
echo "OK: development auth reconciles and safely removes a matching one-shot after TERM races its ID capture"

: >"$tmp/auth-run-uncertain.log"
auth_run_uncertain_status=0
(
  while [ ! -e "$tmp/auth-run-uncertain.ready" ]; do sleep 0.01; done
  kill -TERM "$(sed -n '1p' "$tmp/auth-run-uncertain.pid")"
  : >"$tmp/auth-run-uncertain.release"
) &
auth_run_uncertain_driver=$!
HOME=$tmp/home PATH=$fake_bin:$PATH FAKE_UNAME=Linux FAKE_UID=1234 FAKE_GID=5678 \
  TEST_AUTH_STATE=$tmp/auth-state TEST_DOCKER_LOG=$tmp/auth-run-uncertain.log \
  TEST_PROXY_EXISTS=1 TEST_PROXY_RUNNING=1 TEST_AUTH_RUN_PAUSE=$tmp/auth-run-uncertain \
  TEST_AUTH_RECONCILE_UNCERTAIN=1 \
  "$repo_root/scripts/compose.sh" auth codex >"$tmp/auth-run-uncertain.out" 2>&1 ||
  auth_run_uncertain_status=$?
wait "$auth_run_uncertain_driver"
[ "$auth_run_uncertain_status" = 143 ] || {
  echo "MISMATCH: development uncertain post-create signal exit was $auth_run_uncertain_status, expected 143" >&2
  exit 1
}
[ -s "$tmp/auth-state" ]
[ -d "$tmp/home/.centurion/.cli-proxy-api-auth.lock" ]
grep -F 'retaining its lifecycle lock' "$tmp/auth-run-uncertain.out" >/dev/null
! grep -F 'rm --force fixture-auth' "$tmp/auth-run-uncertain.log" >/dev/null
! grep -F 'create centurion-cli-proxy-api' "$tmp/auth-run-uncertain.log" >/dev/null
! grep -F 'start centurion-cli-proxy-api' "$tmp/auth-run-uncertain.log" >/dev/null
rm -f "$tmp/auth-state"
rmdir "$tmp/home/.centurion/.cli-proxy-api-auth.lock"
echo "OK: development auth retains its lock and prior canonical absence when post-create ownership stays uncertain"

if HOME=$tmp/home PATH=$fake_bin:$PATH FAKE_UNAME=Linux \
    FAKE_UID=1234 FAKE_GID=5678 CENTURION_PORT=18317 \
    DOCKER_MARKER=$tmp/colliding-port-docker \
    "$repo_root/scripts/compose.sh" config >"$tmp/colliding-port.out" 2>&1; then
  echo "MISMATCH: colliding daemon and proxy ports unexpectedly succeeded" >&2
  exit 1
fi
grep -q 'CLIProxyAPI API and daemon host ports must be distinct' \
  "$tmp/colliding-port.out"
[ ! -e "$tmp/colliding-port-docker" ] || {
  echo "MISMATCH: colliding stack-local ports invoked Docker" >&2
  exit 1
}
echo "OK: stack-local port collisions fail before Docker invocation"

if HOME=$tmp/home PATH=$fake_bin:$PATH FAKE_UNAME=Linux \
    FAKE_UID=1234 FAKE_GID=5678 CENTURION_PORT=047932 CLIPROXYAPI_PORT=47932 \
    DOCKER_MARKER=$tmp/canonical-collision-docker \
    "$repo_root/scripts/compose.sh" config >"$tmp/canonical-collision.out" 2>&1; then
  echo "MISMATCH: equivalent decimal port spellings unexpectedly succeeded" >&2
  exit 1
fi
grep -q 'CLIProxyAPI API and daemon host ports must be distinct' "$tmp/canonical-collision.out"
[ ! -e "$tmp/canonical-collision-docker" ]
echo "OK: development launcher compares canonical decimal port values"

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
