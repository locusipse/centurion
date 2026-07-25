#!/bin/sh
set -eu

repo_root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
tmp_unresolved=$(mktemp -d "${TMPDIR:-/tmp}/centurion-launcher.XXXXXX")
tmp=$(CDPATH= cd -- "$tmp_unresolved" && pwd -P)
trap 'rm -rf "$tmp"' EXIT HUP INT TERM

home=$tmp/home
root=$home/.centurion
revision=0123456789abcdef0123456789abcdef01234567
release=$root/releases/$revision
image_id=sha256:aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa
image_tag=centuriond:local-$revision
fake_bin=$tmp/bin
docker_log=$tmp/docker.log
volume_state=$tmp/volume-present
prior_running=$tmp/prior-running
after_down_marker=$tmp/after-down
candidate_state=$tmp/candidate-present
auth_state=$tmp/auth-state

mkdir -p "$release/bin" "$release/lib" "$root/cli-proxy-api/auth" \
  "$root/cli-proxy-api/logs" "$home/.centurion" "$tmp/seam-home" "$fake_bin"
chmod 0700 "$home" "$root" "$root/releases" "$release" \
  "$root/cli-proxy-api" "$root/cli-proxy-api/auth" \
  "$root/cli-proxy-api/logs" "$home/.centurion" "$tmp/seam-home"
chmod 0755 "$release/bin" "$release/lib"
cp "$repo_root/packaging/installed/centurion-stack" "$release/bin/centurion-stack"
cp "$repo_root/packaging/installed/compose.yaml" "$release/compose.yaml"
cp "$repo_root/packaging/installed/compose.remote-tls.yaml" "$release/compose.remote-tls.yaml"
printf '#!/bin/sh\nexit 2\n' >"$release/bin/centurion"
chmod 0755 "$release/bin/centurion" "$release/bin/centurion-stack"
chmod 0644 "$release/compose.yaml" "$release/compose.remote-tls.yaml"
cp "$repo_root/packaging/installed/cli-proxy-api-config.yaml" \
  "$root/cli-proxy-api/config.yaml"
chmod 0600 "$root/cli-proxy-api/config.yaml"
printf '{}\n' >"$root/config"
printf '%064d\n' 0 >"$root/token"
printf '%s\n' '{"schema":1,"remote":{"enabled":true,"bind":"0.0.0.0:7744","trust_roots":"/home/centurion/.centurion/service-plane-trust-roots.pem","certificate":"/home/centurion/.centurion/service-plane-certificate.pem","private_key":"/home/centurion/.centurion/service-plane-private-key.pem"}}' >"$root/service-plane.json"
: >"$root/service-plane-trust-roots.pem"
: >"$root/service-plane-certificate.pem"
: >"$root/service-plane-private-key.pem"
chmod 0600 "$root/config" "$root/token" "$root/service-plane.json" \
  "$root/service-plane-trust-roots.pem" "$root/service-plane-certificate.pem" \
  "$root/service-plane-private-key.pem"
ln -s "releases/$revision" "$root/current"
ln -s "current/bin" "$root/bin"

cat >"$release/release.env" <<EOF
CENTURION_RELEASE_REVISION=$revision
CENTURIOND_IMAGE_ID=$image_id
CENTURIOND_IMAGE_TAG=$image_tag
EOF
cat >"$release/release.json" <<EOF
{
  "schema": 1,
  "revision": "$revision",
  "host_platform": "darwin",
  "daemon_image_id": "$image_id",
  "daemon_image_tag": "$image_tag"
}
EOF
chmod 0644 "$release/release.env" "$release/release.json"
CENTURION_RELEASE=$release python3 - <<'PY'
import hashlib, json, os, pathlib
release = pathlib.Path(os.environ["CENTURION_RELEASE"])
assets = {path.relative_to(release).as_posix(): hashlib.sha256(path.read_bytes()).hexdigest()
          for path in sorted(release.rglob("*")) if path.is_file()}
(release / "release-digests.json").write_text(
    json.dumps({"schema": 1, "directories": ["bin", "lib"], "assets": assets},
               indent=2, sort_keys=True) + "\n")
PY
chmod 0644 "$release/release-digests.json"

cat >"$fake_bin/uname" <<'EOF'
#!/bin/sh
echo "${TEST_PLATFORM:-Darwin}"
EOF
cat >"$fake_bin/id" <<'EOF'
#!/bin/sh
case ${1:-} in
  -u) echo "${TEST_UID:-501}" ;;
  -g) echo "${TEST_GID:-20}" ;;
  *) exit 2 ;;
esac
EOF
cat >"$fake_bin/docker" <<'EOF'
#!/bin/sh
set -eu
log=${TEST_DOCKER_LOG:?}
printf '%s\n' "$*" >>"$log"
assert_compose_environment_sanitized() {
  for variable in COMPOSE_PROJECT_NAME COMPOSE_FILE COMPOSE_PATH_SEPARATOR \
      COMPOSE_PROFILES COMPOSE_COMPATIBILITY; do
    eval 'present=${'"$variable"'+x}'
    [ -z "$present" ] || {
      echo "inherited $variable reached Docker Compose" >&2
      exit 97
    }
  done
}
case "${1:-} ${2:-}" in
  "compose version") assert_compose_environment_sanitized; exit 0 ;;
  "image inspect")
    last=
    for argument in "$@"; do last=$argument; done
    case $last in
      sha256:*) printf '%s\n' "${TEST_IMAGE_ID:?}" ;;
      centuriond:*) printf '%s\n' "${TEST_TAG_IMAGE_ID:-${TEST_IMAGE_ID:?}}" ;;
      *) exit 1 ;;
    esac
    ;;
  "inspect --format")
    last=
    for argument in "$@"; do last=$argument; done
    case $last in
      centurion-centurion-cli-proxy-api-1)
        if [ "${TEST_AUTH_RECONCILE_UNCERTAIN:-0}" = 1 ] &&
           [ -s "${TEST_AUTH_STATE:-/nonexistent}" ]; then exit 41
        elif [ "${TEST_FOREIGN_AUTH_COLLISION:-0}" = 1 ]; then echo fixture-foreign
        elif [ -s "${TEST_AUTH_STATE:-/nonexistent}" ]; then echo fixture-auth
        elif [ "${TEST_PROXY_EXISTS:-0}" = 1 ]; then echo fixture-proxy
        else exit 1; fi
        ;;
      fixture-proxy)
        if [ "${TEST_BAD_PROXY_LABEL:-0}" = 1 ]; then
          echo 'fixture-proxy foreign centurion-cli-proxy-api False '
        elif case $* in *'{{with index .Config.Labels "io.centurion.auth.nonce"}}'*) true ;; *) false ;; esac; then
          echo 'fixture-proxy centurion centurion-cli-proxy-api False '
        else
          echo 'fixture-proxy centurion centurion-cli-proxy-api False <no value>'
        fi
        ;;
      fixture-auth)
        nonce=$(cat "${TEST_AUTH_STATE:?}")
        echo "fixture-auth centurion centurion-cli-proxy-api True $nonce"
        ;;
      fixture-existing)
        [ "${TEST_EXISTING_INSPECT_FAIL:-0}" = 0 ] || exit 1
        case "$*" in
          *io.centurion.release.revision*) printf '%s\n' "${TEST_EXISTING_REVISION:?}" ;;
          *io.centurion.release.daemon-image-id*) printf '%s\n' "${TEST_EXISTING_RECORDED_IMAGE:-${TEST_EXISTING_IMAGE:-${TEST_IMAGE_ID:?}}}" ;;
          *) printf '%s\n' "${TEST_EXISTING_IMAGE:-${TEST_IMAGE_ID:?}}" ;;
        esac
        ;;
      fixture-candidate)
        [ "${TEST_CANDIDATE_INSPECT_FAIL:-0}" = 0 ] || exit 1
        printf '%s\n' "${TEST_CANDIDATE_IMAGE:-${TEST_IMAGE_ID:?}}"
        ;;
      *) printf '%s\n' "${TEST_CONTAINER_IMAGE:-${TEST_IMAGE_ID:?}}" ;;
    esac
    ;;
  "ps --all")
    case "$*" in
      "ps --all --quiet --filter name=^/centurion-centurion-cli-proxy-api-1$")
        [ "${TEST_AUTH_RECONCILE_UNCERTAIN:-0}" = 0 ] || exit 41
        [ -s "${TEST_AUTH_STATE:-/nonexistent}" ] && echo fixture-auth || : ;;
      *) exit 2 ;;
    esac
    ;;
  "logs --follow")
    [ "${TEST_AUTH_SIGNAL:-0}" = 0 ] || kill -TERM "$PPID"
    echo 'http://localhost:1455/auth/callback'
    ;;
  "wait fixture-auth")
    if [ "${TEST_AUTH_FAIL:-0}" = 1 ]; then echo 42; else echo "${TEST_AUTH_EXIT:-0}"; fi ;;
  "rm --force")
    case ${3:-} in
      fixture-auth) rm -f "${TEST_AUTH_STATE:?}" ;;
      fixture-foreign) echo 'foreign container removal attempted' >&2; exit 99 ;;
      *) exit 2 ;;
    esac
    ;;
  "inspect centurion-verify-"*"-centuriond-1")
    [ "${TEST_CANDIDATE_CONTAINER_COLLISION:-0}" = 1 ] && exit 0 || exit 1
    ;;
  "inspect centurion-verify-"*"-centuriond_1")
    [ "${TEST_CANDIDATE_COMPATIBILITY_CONTAINER_COLLISION:-0}" = 1 ] && exit 0 || exit 1
    ;;
  "volume inspect")
    case "$*" in
      *centurion-verify-*_centuriond-db*) [ "${TEST_CANDIDATE_VOLUME_COLLISION:-0}" = 1 ] && exit 0 || exit 1 ;;
    esac
    [ -e "${TEST_VOLUME_STATE:?}" ] || exit 1
    case "$*" in
      *com.docker.compose.project*) echo centurion ;;
      *com.docker.compose.volume*) echo "${TEST_VOLUME_LABEL:-centuriond-db}" ;;
      *) echo fixture-volume ;;
    esac
    ;;
  "volume rm") rm -f "${TEST_VOLUME_STATE:?}" ;;
  "network inspect") [ "${TEST_CANDIDATE_NETWORK_COLLISION:-0}" = 1 ] && exit 0 || exit 1 ;;
  "compose --compatibility=false")
    assert_compose_environment_sanitized
    [ "${3:-}" = --project-name ] || {
      echo "Compose compatibility mode was not pinned before project selection" >&2
      exit 97
    }
    printf 'compose-env platform=%s uid=%s gid=%s proxy_uid=%s proxy_gid=%s\n' \
      "${CENTURION_HOST_PLATFORM:?}" "${CENTURION_HOST_UID:?}" \
      "${CENTURION_HOST_GID:?}" "${CENTURION_CLIPROXYAPI_UID:?}" \
      "${CENTURION_CLIPROXYAPI_GID:?}" >>"$log"
    printf 'compose-env remote_tls_port=%s\n' "${CENTURION_REMOTE_TLS_PORT-}" >>"$log"
    case "$*" in
      *" create --no-deps "*)
        echo "unsupported create --no-deps invocation reached fake Compose" >&2
        exit 97
        ;;
      *" ps --all --quiet centuriond")
        case "$*" in
          *"--project-name centurion-verify-"*)
            if [ -e "${TEST_CANDIDATE_STATE:?}" ]; then
              echo fixture-candidate
            fi
            ;;
          *) [ -z "${TEST_EXISTING_ID:-}" ] || echo "$TEST_EXISTING_ID" ;;
        esac
        ;;
      *" ps --all --quiet centurion-cli-proxy-api")
        [ "${TEST_AUTH_PS_FAIL:-0}" = 0 ] || exit 41
        if [ "${TEST_AUTH_PRECREATE_SIGNAL:-0}" = 1 ]; then
          launcher_pid=$(ps -o ppid= -p "$PPID" | tr -d ' ')
          kill -TERM "$launcher_pid"
        fi
        [ "${TEST_PROXY_EXISTS:-0}" = 1 ] && echo fixture-proxy || :
        ;;
      *" ps --quiet centurion-cli-proxy-api")
        [ "${TEST_AUTH_RUNNING_PS_FAIL:-0}" = 0 ] || exit 42
        [ "${TEST_PROXY_RUNNING:-0}" = 1 ] && echo fixture-proxy || :
        ;;
      *" run --detach --no-deps --name centurion-centurion-cli-proxy-api-1 "*)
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
        echo fixture-auth
        ;;
      *"--project-name centurion-verify-"*" up --no-start --no-deps centuriond")
        : >"${TEST_CANDIDATE_STATE:?}"
        [ "${TEST_PARTIAL_CREATE_FAIL:-0}" = 0 ] || exit 1
        ;;
      *"--project-name centurion-verify-"*" down --volumes --remove-orphans")
        [ "${TEST_CANDIDATE_CLEANUP_FAIL:-0}" = 0 ] || exit 1
        rm -f "${TEST_CANDIDATE_STATE:?}"
        ;;
      *" --project-name centurion "*" down"*)
        [ -z "${TEST_AFTER_DOWN_MARKER:-}" ] || : >"$TEST_AFTER_DOWN_MARKER"
        [ -z "${TEST_AFTER_DOWN_COMMAND:-}" ] || "$TEST_AFTER_DOWN_COMMAND"
        ;;
      *) : ;;
    esac
    ;;
  *) echo "unexpected docker invocation: $*" >&2; exit 2 ;;
esac
EOF
chmod 0755 "$fake_bin/uname" "$fake_bin/id" "$fake_bin/docker"

launcher=$release/bin/centurion-stack
run_launcher() {
  HOME=${TEST_HOME:-$home} PATH="$fake_bin:$PATH" \
    TEST_DOCKER_LOG=$docker_log TEST_IMAGE_ID=$image_id \
    TEST_PLATFORM=${TEST_PLATFORM:-Darwin} \
    TEST_UID=${TEST_UID:-501} TEST_GID=${TEST_GID:-20} \
    TEST_TAG_IMAGE_ID=${TEST_TAG_IMAGE_ID:-$image_id} \
    TEST_CONTAINER_IMAGE=${TEST_CONTAINER_IMAGE:-$image_id} \
    TEST_EXISTING_ID=${TEST_EXISTING_ID:-} \
    TEST_EXISTING_IMAGE=${TEST_EXISTING_IMAGE:-$image_id} \
    TEST_EXISTING_REVISION=${TEST_EXISTING_REVISION:-$revision} \
    TEST_EXISTING_RECORDED_IMAGE=${TEST_EXISTING_RECORDED_IMAGE:-${TEST_EXISTING_IMAGE:-$image_id}} \
    TEST_PROXY_EXISTS=${TEST_PROXY_EXISTS:-0} \
    TEST_PROXY_RUNNING=${TEST_PROXY_RUNNING:-0} \
    TEST_AUTH_FAIL=${TEST_AUTH_FAIL:-0} \
    TEST_AUTH_SIGNAL=${TEST_AUTH_SIGNAL:-0} \
    TEST_AUTH_EXIT=${TEST_AUTH_EXIT:-0} \
    TEST_AUTH_STATE=$auth_state \
    TEST_FOREIGN_AUTH_COLLISION=${TEST_FOREIGN_AUTH_COLLISION:-0} \
    TEST_BAD_PROXY_LABEL=${TEST_BAD_PROXY_LABEL:-0} \
    TEST_AUTH_CREATE_FAIL=${TEST_AUTH_CREATE_FAIL:-0} \
    TEST_AUTH_PS_FAIL=${TEST_AUTH_PS_FAIL:-0} \
    TEST_AUTH_RUNNING_PS_FAIL=${TEST_AUTH_RUNNING_PS_FAIL:-0} \
    TEST_AUTH_PRECREATE_SIGNAL=${TEST_AUTH_PRECREATE_SIGNAL:-0} \
    TEST_AUTH_RUN_PAUSE=${TEST_AUTH_RUN_PAUSE:-} \
    TEST_AUTH_RECONCILE_UNCERTAIN=${TEST_AUTH_RECONCILE_UNCERTAIN:-0} \
    TEST_EXISTING_INSPECT_FAIL=${TEST_EXISTING_INSPECT_FAIL:-0} \
    TEST_CANDIDATE_IMAGE=${TEST_CANDIDATE_IMAGE:-$image_id} \
    TEST_CANDIDATE_INSPECT_FAIL=${TEST_CANDIDATE_INSPECT_FAIL:-0} \
    TEST_CANDIDATE_STATE=$candidate_state \
    TEST_CANDIDATE_CONTAINER_COLLISION=${TEST_CANDIDATE_CONTAINER_COLLISION:-0} \
    TEST_CANDIDATE_COMPATIBILITY_CONTAINER_COLLISION=${TEST_CANDIDATE_COMPATIBILITY_CONTAINER_COLLISION:-0} \
    TEST_CANDIDATE_NETWORK_COLLISION=${TEST_CANDIDATE_NETWORK_COLLISION:-0} \
    TEST_CANDIDATE_VOLUME_COLLISION=${TEST_CANDIDATE_VOLUME_COLLISION:-0} \
    TEST_PARTIAL_CREATE_FAIL=${TEST_PARTIAL_CREATE_FAIL:-0} \
    TEST_CANDIDATE_CLEANUP_FAIL=${TEST_CANDIDATE_CLEANUP_FAIL:-0} \
    TEST_AFTER_DOWN_MARKER=${TEST_AFTER_DOWN_MARKER:-} \
    TEST_AFTER_DOWN_COMMAND=${TEST_AFTER_DOWN_COMMAND:-} \
    TEST_VOLUME_LABEL=${TEST_VOLUME_LABEL:-centuriond-db} \
    TEST_VOLUME_STATE=$volume_state env -u CENTURION_INSTALL_ROOT "$launcher" "$@"
}

set_release_platform() {
  CENTURION_RELEASE=$release CENTURION_TEST_PLATFORM=$1 python3 - <<'PY'
import hashlib, json, os, pathlib
release = pathlib.Path(os.environ["CENTURION_RELEASE"])
metadata_path = release / "release.json"
metadata = json.loads(metadata_path.read_text())
metadata["host_platform"] = os.environ["CENTURION_TEST_PLATFORM"]
metadata_path.write_text(json.dumps(metadata, indent=2, sort_keys=True) + "\n")
digest_path = release / "release-digests.json"
document = json.loads(digest_path.read_text())
document["assets"]["release.json"] = hashlib.sha256(metadata_path.read_bytes()).hexdigest()
digest_path.write_text(json.dumps(document, indent=2, sort_keys=True) + "\n")
PY
  chmod 0644 "$release/release.json" "$release/release-digests.json"
}

: >"$docker_log"
COMPOSE_PROJECT_NAME=hostile-project COMPOSE_FILE=/tmp/hostile.yaml \
  COMPOSE_PATH_SEPARATOR=';' COMPOSE_PROFILES=hostile \
  COMPOSE_COMPATIBILITY=1 run_launcher up
candidate_name=$(sed -n 's/^inspect \(centurion-verify-[0-9a-f]*-centuriond-1\)$/\1/p' "$docker_log" | sed -n '1p')
[ "${#candidate_name}" -eq 62 ]
case $candidate_name in
  centurion-verify-????????????????????????????????-centuriond-1) ;;
  *) echo "verification container did not use the bounded Compose-v2 name: $candidate_name" >&2; exit 1 ;;
esac
grep -F 'compose-env platform=darwin uid=1000 gid=1000 proxy_uid=1000 proxy_gid=1000' "$docker_log" >/dev/null
grep -F 'compose-env remote_tls_port=7744' "$docker_log" >/dev/null
grep -F -- "--project-name centurion-verify-" "$docker_log" | grep -F ' up --no-start --no-deps centuriond' >/dev/null
grep -F -- "--project-name centurion-verify-" "$docker_log" | grep -F ' down --volumes --remove-orphans' >/dev/null
grep -F "compose --compatibility=false --project-name centurion --project-directory $root --file $release/compose.yaml --file $release/compose.remote-tls.yaml create --force-recreate" "$docker_log" >/dev/null
grep -F "inspect --format {{.Image}} fixture-candidate" "$docker_log" >/dev/null
grep -F "compose --compatibility=false --project-name centurion --project-directory $root --file $release/compose.yaml --file $release/compose.remote-tls.yaml start" "$docker_log" >/dev/null
create_line=$(grep -n ' create --force-recreate$' "$docker_log" | cut -d: -f1)
inspect_line=$(grep -n '^inspect --format .*fixture-candidate$' "$docker_log" | cut -d: -f1)
start_line=$(grep -n ' start$' "$docker_log" | cut -d: -f1)
test "$inspect_line" -lt "$create_line" && test "$create_line" -lt "$start_line"
echo "OK: up verifies an isolated candidate before replacing and starting the installed stack"
echo "OK: inherited Compose project/file/profile/path/compatibility selectors are stripped"

# Default local-only policy must not select or reserve the remote-TLS overlay.
printf '%s\n' '{"schema":1,"remote":{"enabled":false}}' >"$root/service-plane.json"
: >"$docker_log"
run_launcher status
if grep -F -- "--file $release/compose.remote-tls.yaml" "$docker_log" >/dev/null; then
  echo "local-only policy unexpectedly selected the remote TLS Compose overlay" >&2
  exit 1
fi
grep -F 'compose-env remote_tls_port=' "$docker_log" >/dev/null
printf '%s\n' '{"schema":1,"remote":{"enabled":true,"bind":"127.0.0.1:7744","trust_roots":"/home/centurion/.centurion/service-plane-trust-roots.pem","certificate":"/home/centurion/.centurion/service-plane-certificate.pem","private_key":"/home/centurion/.centurion/service-plane-private-key.pem"}}' >"$root/service-plane.json"
: >"$docker_log"
if run_launcher status >"$tmp/remote-loopback.out" 2>&1; then
  echo "remote loopback policy unexpectedly reached Compose" >&2
  exit 1
fi
grep -F 'installed remote TLS listener must bind 0.0.0.0 inside the container' \
  "$tmp/remote-loopback.out" >/dev/null
if grep -F -- '--project-name' "$docker_log" >/dev/null; then
  echo "remote loopback policy reached an operational Compose command" >&2
  exit 1
fi
printf '%s\n' '{"schema":1,"remote":{"enabled":true,"bind":"0.0.0.0:7744","trust_roots":"/home/centurion/.centurion/service-plane-trust-roots.pem","certificate":"/home/centurion/.centurion/service-plane-certificate.pem","private_key":"/home/centurion/.centurion/service-plane-private-key.pem"}}' >"$root/service-plane.json"
echo "OK: local-only policy selects no remote TLS Compose overlay or host port"
echo "OK: remote-enabled installed policy requires a container-reachable 0.0.0.0 bind"

set_release_platform linux
: >"$docker_log"
TEST_PLATFORM=Linux TEST_UID=2345 TEST_GID=3456 run_launcher status
grep -F 'compose-env platform=linux uid=2345 gid=3456 proxy_uid=2345 proxy_gid=3456' "$docker_log" >/dev/null
: >"$docker_log"
if TEST_PLATFORM=Linux TEST_UID=0 TEST_GID=3456 run_launcher status >"$tmp/linux-root.out" 2>&1; then
  echo "Linux root identity unexpectedly reached startup" >&2
  exit 1
fi
grep -F 'must run with non-root container identities' "$tmp/linux-root.out" >/dev/null
test ! -s "$docker_log"
unset TEST_PLATFORM TEST_UID TEST_GID
set_release_platform darwin
echo "OK: Darwin uses fixed 1000:1000 while Linux propagates non-root host IDs and rejects root before Docker"

for missing_name in config token; do
  mv "$root/$missing_name" "$root/$missing_name.saved"
  : >"$docker_log"
  if run_launcher status >"$tmp/missing-$missing_name.out" 2>&1; then
    echo "missing daemon $missing_name unexpectedly reached Compose" >&2
    exit 1
  fi
  grep -F "$root/$missing_name is missing; rerun the installer" \
    "$tmp/missing-$missing_name.out" >/dev/null
  if grep -F -- '--project-name' "$docker_log" >/dev/null; then
    echo "missing daemon $missing_name reached an operational Compose command" >&2
    exit 1
  fi
  mv "$root/$missing_name.saved" "$root/$missing_name"
done
cp "$root/config" "$tmp/config.valid"
printf '{"port": 1, "port": 2}\n' >"$root/config"
: >"$docker_log"
if run_launcher status >"$tmp/malformed-config.out" 2>&1; then
  echo "malformed daemon config unexpectedly reached Compose" >&2
  exit 1
fi
grep -F 'duplicate "port" keys are ambiguous' "$tmp/malformed-config.out" >/dev/null
test -z "$(grep -F -- '--project-name' "$docker_log" || :)"
mv "$tmp/config.valid" "$root/config"
chmod 0600 "$root/config"
echo "OK: missing bind-source files and malformed daemon config fail before operational Compose commands"

cp "$root/config" "$tmp/config.valid"
for json_constant in NaN Infinity -Infinity; do
  constant_slug=$(printf '%s' "$json_constant" | sed 's/^-\(.*\)$/negative-\1/' | tr '[:upper:]' '[:lower:]')
  printf '{"ignored":{"constant":%s}}\n' "$json_constant" >"$root/config"
  : >"$docker_log"
  if run_launcher status >"$tmp/non-json-$constant_slug.out" 2>&1; then
    echo "non-JSON constant $json_constant in ignored daemon config data reached Compose" >&2
    exit 1
  fi
  grep -F "non-standard numeric constant $json_constant is not valid JSON" \
    "$tmp/non-json-$constant_slug.out" >/dev/null
  test -z "$(grep -F -- '--project-name' "$docker_log" || :)"
done
mv "$tmp/config.valid" "$root/config"
chmod 0600 "$root/config"
echo "OK: NaN and positive/negative infinity in ignored config fields fail before operational Compose commands"

: >"$docker_log"
printf 'credential sentinel\n' >"$root/cli-proxy-api/auth/provider.json"
printf 'log sentinel\n' >"$root/cli-proxy-api/logs/proxy.log"
chmod 0600 "$root/cli-proxy-api/auth/provider.json"
chmod 0644 "$root/cli-proxy-api/logs/proxy.log"
run_launcher down
grep -F " down" "$docker_log" >/dev/null
if grep -E -- '(^| )(--volumes|-v)( |$)' "$docker_log" >/dev/null; then
  echo "ordinary down unexpectedly requested volume removal" >&2
  exit 1
fi
grep -F 'credential sentinel' "$root/cli-proxy-api/auth/provider.json" >/dev/null
test -e "$volume_state" || :
echo "OK: down omits volume deletion and preserves host provider authentication"

: >"$docker_log"
TEST_EXISTING_ID=fixture-existing run_launcher restart
run_launcher status
run_launcher logs --tail 25 centuriond
grep -F 'inspect --format {{.Image}} fixture-existing' "$docker_log" >/dev/null
grep -F ' restart' "$docker_log" >/dev/null
if grep -F ' create --force-recreate' "$docker_log" >/dev/null; then
  echo "restart unnecessarily replaced an already verified daemon container" >&2
  exit 1
fi
grep -F ' ps --all' "$docker_log" >/dev/null
grep -F ' logs --tail 25 centuriond' "$docker_log" >/dev/null
echo "OK: restart, status, and logs use the stable installed Compose project"

for restricted_command in auth purge-state; do
  : >"$docker_log"
  case $restricted_command in
    auth) set -- auth codex ;;
    purge-state) set -- purge-state --confirm 'DELETE CENTURION AUTH LOGS AND DATABASE' ;;
  esac
  if (TEST_HOME=$tmp/seam-home CENTURION_TEST_COMPOSE_PROJECT=centurion-e2e \
      run_launcher "$@") >"$tmp/restricted-$restricted_command.out" 2>&1; then
    echo "synthetic Compose project unexpectedly reached $restricted_command" >&2
    exit 1
  fi
  grep -F 'CENTURION_TEST_COMPOSE_PROJECT is unavailable for canonical auth and purge-state operations' \
    "$tmp/restricted-$restricted_command.out" >/dev/null
  test ! -s "$docker_log" || {
    echo "synthetic Compose project reached Docker during $restricted_command" >&2
    cat "$docker_log" >&2
    exit 1
  }
done
echo "OK: synthetic project seam rejects auth and purge before canonical Docker resources are inspected or mutated"

: >"$docker_log"
TEST_PROXY_EXISTS=1 TEST_PROXY_RUNNING=1 run_launcher auth codex
grep -F ' stop centurion-cli-proxy-api' "$docker_log" >/dev/null
grep -F ' rm --force --stop centurion-cli-proxy-api' "$docker_log" >/dev/null
grep -F ' run --detach --no-deps --name centurion-centurion-cli-proxy-api-1 --label io.centurion.auth.nonce=' "$docker_log" | grep -F -- '--publish 127.0.0.1:1455:1455 centurion-cli-proxy-api /bin/sh -c umask 077; exec /CLIProxyAPI/CLIProxyAPI "$@" sh -no-browser --codex-login' >/dev/null
grep -F 'rm --force fixture-auth' "$docker_log" >/dev/null
grep -F ' create centurion-cli-proxy-api' "$docker_log" >/dev/null
grep -F ' start centurion-cli-proxy-api' "$docker_log" >/dev/null
test ! -e "$root/.cli-proxy-api-auth.lock"
run_launcher auth claude
grep -F ' run --detach --no-deps --name centurion-centurion-cli-proxy-api-1 ' "$docker_log" | grep -F -- '--publish 127.0.0.1:54545:54545 centurion-cli-proxy-api /bin/sh -c umask 077; exec /CLIProxyAPI/CLIProxyAPI "$@" sh -no-browser --claude-login' >/dev/null
run_launcher auth antigravity
grep -F ' run --detach --no-deps --name centurion-centurion-cli-proxy-api-1 ' "$docker_log" | grep -F -- '--publish 127.0.0.1:51121:51121 centurion-cli-proxy-api /bin/sh -c umask 077; exec /CLIProxyAPI/CLIProxyAPI "$@" sh -no-browser --antigravity-login' >/dev/null
grep -F 'credential sentinel' "$root/cli-proxy-api/auth/provider.json" >/dev/null
if run_launcher auth unsupported >"$tmp/auth.out" 2>&1; then
  echo "unsupported provider authentication unexpectedly succeeded" >&2
  exit 1
fi
grep -F "unsupported provider 'unsupported'" "$tmp/auth.out" >/dev/null
echo "OK: provider auth temporarily publishes each pinned provider callback and restores the prior proxy state"

: >"$docker_log"
if TEST_AUTH_PS_FAIL=1 run_launcher auth codex >"$tmp/auth-ps-failure.out" 2>&1; then
  echo "failed pre-creation auth discovery unexpectedly succeeded" >&2
  exit 1
fi
test ! -e "$auth_state"
test ! -e "$root/.cli-proxy-api-auth.lock"
test -z "$(grep -E ' (stop|rm|run|create|start) centurion-cli-proxy-api' "$docker_log" || :)"
unset TEST_AUTH_PS_FAIL
echo "OK: installed auth releases its lock when pre-creation Compose discovery fails"

: >"$docker_log"
if TEST_PROXY_EXISTS=1 TEST_PROXY_RUNNING=1 TEST_AUTH_RUNNING_PS_FAIL=1 \
    run_launcher auth codex >"$tmp/auth-running-ps-failure.out" 2>&1; then
  echo "failed canonical proxy running-state discovery unexpectedly authenticated" >&2
  exit 1
fi
grep -F 'could not determine whether the canonical CLIProxyAPI container is running' \
  "$tmp/auth-running-ps-failure.out" >/dev/null
test ! -e "$auth_state"
test ! -e "$root/.cli-proxy-api-auth.lock"
test -z "$(grep -E ' (stop|rm|run|create|start) centurion-cli-proxy-api' "$docker_log" || :)"
unset TEST_AUTH_RUNNING_PS_FAIL
echo "OK: installed auth fails closed when canonical proxy running-state discovery fails"

: >"$docker_log"
auth_precreate_signal_status=0
TEST_AUTH_PRECREATE_SIGNAL=1 run_launcher auth codex \
  >"$tmp/auth-precreate-signal.out" 2>&1 || auth_precreate_signal_status=$?
[ "$auth_precreate_signal_status" = 143 ] || {
  echo "pre-creation provider authentication signal exit was $auth_precreate_signal_status, expected 143" >&2
  exit 1
}
test ! -e "$auth_state"
test ! -e "$root/.cli-proxy-api-auth.lock"
test -z "$(grep -E ' (stop|rm|run|create|start) centurion-cli-proxy-api' "$docker_log" || :)"
unset TEST_AUTH_PRECREATE_SIGNAL
echo "OK: installed auth releases its lock on a handled pre-creation signal"

: >"$docker_log"
if TEST_FOREIGN_AUTH_COLLISION=1 run_launcher auth codex >"$tmp/auth-collision.out" 2>&1; then
  echo "foreign predictable-name auth collision unexpectedly succeeded" >&2
  exit 1
fi
grep -F 'already owned by an unrelated container' "$tmp/auth-collision.out" >/dev/null
if grep -F 'rm --force fixture-foreign' "$docker_log" >/dev/null; then
  echo "foreign predictable-name container was passed to removal" >&2
  exit 1
fi
test ! -e "$auth_state"
unset TEST_FOREIGN_AUTH_COLLISION

: >"$docker_log"
if TEST_PROXY_EXISTS=1 TEST_BAD_PROXY_LABEL=1 \
    run_launcher auth codex >"$tmp/auth-owner.out" 2>&1; then
  echo "mismatched canonical Compose ownership unexpectedly authenticated" >&2
  exit 1
fi
grep -F 'canonical CLIProxyAPI ownership labels do not match' "$tmp/auth-owner.out" >/dev/null
test ! -e "$auth_state"
unset TEST_BAD_PROXY_LABEL

: >"$docker_log"
if TEST_AUTH_CREATE_FAIL=1 run_launcher auth codex >"$tmp/auth-partial.out" 2>&1; then
  echo "partial one-shot creation unexpectedly authenticated" >&2
  exit 1
fi
grep -F 'rm --force fixture-auth' "$docker_log" >/dev/null
test ! -e "$auth_state"
test ! -e "$root/.cli-proxy-api-auth.lock"
unset TEST_AUTH_CREATE_FAIL

: >"$docker_log"
if CLIPROXYAPI_IMAGE=example.invalid/unproven:latest run_launcher auth codex >"$tmp/auth-image.out" 2>&1; then
  echo "unproven auth image override unexpectedly succeeded" >&2
  exit 1
fi
grep -F 'auth requires the callback-proven image eceasy/cli-proxy-api:v7.2.65' "$tmp/auth-image.out" >/dev/null
test -z "$(grep -F -- '--project-name' "$docker_log" || :)"
unset CLIPROXYAPI_IMAGE TEST_FOREIGN_AUTH_COLLISION TEST_BAD_PROXY_LABEL TEST_AUTH_CREATE_FAIL
echo "OK: auth rejects foreign name/label ownership, safely cleans partial creation, and rejects unproven images"

: >"$docker_log"
if TEST_PROXY_EXISTS=1 TEST_PROXY_RUNNING=1 TEST_AUTH_FAIL=1 \
    run_launcher auth codex >"$tmp/auth-failure.out" 2>&1; then
  echo "failed provider authentication unexpectedly succeeded" >&2
  exit 1
fi
grep -F ' create centurion-cli-proxy-api' "$docker_log" >/dev/null
grep -F ' start centurion-cli-proxy-api' "$docker_log" >/dev/null
test ! -e "$root/.cli-proxy-api-auth.lock"
: >"$docker_log"
if CLIPROXYAPI_PORT=47932 run_launcher status >"$tmp/colliding-ports.out" 2>&1; then
  echo "colliding proxy and daemon ports unexpectedly reached Compose" >&2
  exit 1
fi
grep -F 'CLIProxyAPI API and daemon host ports must be distinct' \
  "$tmp/colliding-ports.out" >/dev/null
test -z "$(grep -F -- '--project-name' "$docker_log" || :)"
unset CLIPROXYAPI_PORT
echo "OK: failed authentication restores the proxy, and stack-local API collisions fail before operational Compose"

: >"$docker_log"
if CENTURION_PORT=047932 CLIPROXYAPI_PORT=47932 \
    run_launcher status >"$tmp/canonical-colliding-ports.out" 2>&1; then
  echo "equivalent decimal proxy and daemon port spellings unexpectedly reached Compose" >&2
  exit 1
fi
grep -F 'CLIProxyAPI API and daemon host ports must be distinct' \
  "$tmp/canonical-colliding-ports.out" >/dev/null
test -z "$(grep -F -- '--project-name' "$docker_log" || :)"
unset CENTURION_PORT CLIPROXYAPI_PORT
echo "OK: installed launcher compares canonical decimal port values"

: >"$docker_log"
auth_signal_status=0
TEST_PROXY_EXISTS=1 TEST_PROXY_RUNNING=1 TEST_AUTH_SIGNAL=1 \
  run_launcher auth codex >"$tmp/auth-signal.out" 2>&1 || auth_signal_status=$?
[ "$auth_signal_status" = 143 ] || {
  echo "provider authentication signal exit was $auth_signal_status, expected 143" >&2
  exit 1
}
grep -F ' create centurion-cli-proxy-api' "$docker_log" >/dev/null
grep -F ' start centurion-cli-proxy-api' "$docker_log" >/dev/null
test ! -e "$root/.cli-proxy-api-auth.lock"
echo "OK: a handled authentication signal removes the one-shot lifecycle and restores the proxy"

: >"$docker_log"
auth_run_signal_status=0
(
  while [ ! -e "$tmp/auth-run-signal.ready" ]; do sleep 0.01; done
  kill -TERM "$(sed -n '1p' "$tmp/auth-run-signal.pid")"
  : >"$tmp/auth-run-signal.release"
) &
auth_run_signal_driver=$!
TEST_PROXY_EXISTS=1 TEST_PROXY_RUNNING=1 TEST_AUTH_RUN_PAUSE=$tmp/auth-run-signal \
  run_launcher auth codex >"$tmp/auth-run-signal.out" 2>&1 || auth_run_signal_status=$?
wait "$auth_run_signal_driver"
[ "$auth_run_signal_status" = 143 ] || {
  echo "post-create provider authentication signal exit was $auth_run_signal_status, expected 143" >&2
  exit 1
}
test ! -e "$auth_state"
test ! -e "$root/.cli-proxy-api-auth.lock"
grep -F 'rm --force fixture-auth' "$docker_log" >/dev/null
grep -F ' create centurion-cli-proxy-api' "$docker_log" >/dev/null
grep -F ' start centurion-cli-proxy-api' "$docker_log" >/dev/null
echo "OK: installed auth reconciles and safely removes a matching one-shot after TERM races its ID capture"

: >"$docker_log"
auth_run_uncertain_status=0
(
  while [ ! -e "$tmp/auth-run-uncertain.ready" ]; do sleep 0.01; done
  kill -TERM "$(sed -n '1p' "$tmp/auth-run-uncertain.pid")"
  : >"$tmp/auth-run-uncertain.release"
) &
auth_run_uncertain_driver=$!
TEST_PROXY_EXISTS=1 TEST_PROXY_RUNNING=1 TEST_AUTH_RUN_PAUSE=$tmp/auth-run-uncertain \
  TEST_AUTH_RECONCILE_UNCERTAIN=1 \
  run_launcher auth codex >"$tmp/auth-run-uncertain.out" 2>&1 || auth_run_uncertain_status=$?
wait "$auth_run_uncertain_driver"
[ "$auth_run_uncertain_status" = 143 ] || {
  echo "uncertain post-create provider authentication signal exit was $auth_run_uncertain_status, expected 143" >&2
  exit 1
}
test -s "$auth_state"
test -d "$root/.cli-proxy-api-auth.lock"
grep -F 'retaining its lifecycle lock' "$tmp/auth-run-uncertain.out" >/dev/null
if grep -F 'rm --force fixture-auth' "$docker_log" >/dev/null ||
   grep -F ' create centurion-cli-proxy-api' "$docker_log" >/dev/null ||
   grep -F ' start centurion-cli-proxy-api' "$docker_log" >/dev/null; then
  echo "uncertain post-create cleanup removed a container or restored the canonical proxy" >&2
  exit 1
fi
rm -f "$auth_state"
rmdir "$root/.cli-proxy-api-auth.lock"
echo "OK: installed auth retains its lock and prior canonical absence when post-create ownership stays uncertain"

: >"$docker_log"
bad_id=sha256:bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb
TEST_EXISTING_ID=
if TEST_TAG_IMAGE_ID=$bad_id run_launcher up >"$tmp/tag.out" 2>&1; then
  echo "mismatched diagnostic tag unexpectedly started" >&2
  exit 1
fi
grep -F "not $image_id" "$tmp/tag.out" >/dev/null
if grep -F ' create --force-recreate' "$docker_log" >/dev/null; then
  echo "tag mismatch reached Compose create" >&2
  exit 1
fi
: >"$docker_log"
if TEST_TAG_IMAGE_ID=$image_id TEST_CANDIDATE_IMAGE=$bad_id \
    run_launcher up >"$tmp/container.out" 2>&1; then
  echo "mismatched isolated candidate unexpectedly started" >&2
  exit 1
fi
grep -F 'isolated centuriond verification container uses' "$tmp/container.out" >/dev/null || {
  cat "$tmp/container.out" >&2
  exit 1
}
if grep -F -- '--project-name centurion --project-directory' "$docker_log" | grep -F ' create --force-recreate' >/dev/null; then
  echo "candidate identity mismatch replaced the installed stack" >&2
  exit 1
fi
grep -F -- '--project-name centurion-verify-' "$docker_log" | grep -F ' down --volumes --remove-orphans' >/dev/null
: >"$prior_running"
: >"$docker_log"
if TEST_EXISTING_ID=fixture-existing TEST_EXISTING_IMAGE=$bad_id \
    TEST_CANDIDATE_INSPECT_FAIL=1 run_launcher up >"$tmp/container-inspect.out" 2>&1; then
  echo "uninspectable isolated candidate unexpectedly replaced the prior stack" >&2
  exit 1
fi
grep -F 'could not inspect the isolated centuriond verification container' "$tmp/container-inspect.out" >/dev/null
test -e "$prior_running"
if grep -F -- '--project-name centurion --project-directory' "$docker_log" | grep -F ' create --force-recreate' >/dev/null; then
  echo "candidate inspection failure replaced the prior stack" >&2
  exit 1
fi
grep -F -- '--project-name centurion-verify-' "$docker_log" | grep -F ' down --volumes --remove-orphans' >/dev/null
rm "$prior_running"
echo "OK: image mismatch and candidate-inspection failure clean up before replacing a prior runnable stack"

: >"$prior_running"
: >"$docker_log"
rm -f "$candidate_state"
if TEST_EXISTING_ID=fixture-existing TEST_PARTIAL_CREATE_FAIL=1 \
    run_launcher up >"$tmp/partial-create.out" 2>&1; then
  echo "partial candidate create unexpectedly succeeded" >&2
  exit 1
fi
grep -F 'Compose up --no-start failed to create the isolated' "$tmp/partial-create.out" >/dev/null
test ! -e "$candidate_state"
test -e "$prior_running"
grep -F -- '--project-name centurion-verify-' "$docker_log" | grep -F ' down --volumes --remove-orphans' >/dev/null
if grep -F -- '--project-name centurion --project-directory' "$docker_log" | grep -F ' create --force-recreate' >/dev/null; then
  echo "partial candidate create mutated the canonical stack" >&2
  exit 1
fi
: >"$docker_log"
rm -f "$candidate_state"
if TEST_EXISTING_ID=fixture-existing TEST_PARTIAL_CREATE_FAIL=1 \
    TEST_CANDIDATE_CLEANUP_FAIL=1 run_launcher up >"$tmp/partial-cleanup-fail.out" 2>&1; then
  echo "partial candidate create with cleanup failure unexpectedly succeeded" >&2
  exit 1
fi
grep -F 'could not be removed; the installed stack was left unchanged' "$tmp/partial-cleanup-fail.out" >/dev/null
test -e "$candidate_state"
test -e "$prior_running"
if grep -F -- '--project-name centurion --project-directory' "$docker_log" | grep -E ' create --force-recreate| start$' >/dev/null; then
  echo "candidate cleanup failure created or started the canonical stack" >&2
  exit 1
fi
rm -f "$candidate_state"
TEST_CANDIDATE_CLEANUP_FAIL=0
: >"$docker_log"
if TEST_EXISTING_ID=fixture-existing TEST_CANDIDATE_CONTAINER_COLLISION=1 \
    run_launcher up >"$tmp/candidate-collision.out" 2>&1; then
  echo "verification container collision unexpectedly succeeded" >&2
  exit 1
fi
grep -F 'already has Docker resources; refusing to touch them' "$tmp/candidate-collision.out" >/dev/null
test -e "$prior_running"
grep -E '^inspect centurion-verify-[0-9a-f]{32}-centuriond-1$' "$docker_log" >/dev/null
if grep -F ' down --volumes --remove-orphans' "$docker_log" >/dev/null || grep -F ' create ' "$docker_log" >/dev/null; then
  echo "verification container collision touched collided or canonical resources" >&2
  exit 1
fi
TEST_CANDIDATE_CONTAINER_COLLISION=0
: >"$docker_log"
if TEST_EXISTING_ID=fixture-existing TEST_CANDIDATE_COMPATIBILITY_CONTAINER_COLLISION=1 \
    run_launcher up >"$tmp/candidate-compatibility-collision.out" 2>&1; then
  echo "compatibility-name verification container collision unexpectedly succeeded" >&2
  exit 1
fi
grep -F 'already has Docker resources; refusing to touch them' "$tmp/candidate-compatibility-collision.out" >/dev/null
test -e "$prior_running"
grep -E '^inspect centurion-verify-[0-9a-f]{32}-centuriond_1$' "$docker_log" >/dev/null
if grep -F ' down --volumes --remove-orphans' "$docker_log" >/dev/null || grep -E ' (create|up) ' "$docker_log" >/dev/null; then
  echo "compatibility-name collision touched collided or canonical resources" >&2
  exit 1
fi
TEST_CANDIDATE_COMPATIBILITY_CONTAINER_COLLISION=0
: >"$docker_log"
if TEST_EXISTING_ID=fixture-existing TEST_CANDIDATE_NETWORK_COLLISION=1 \
    run_launcher up >"$tmp/network-collision.out" 2>&1; then
  echo "verification network collision unexpectedly succeeded" >&2
  exit 1
fi
grep -F 'already has Docker resources; refusing to touch them' "$tmp/network-collision.out" >/dev/null
grep -E '^network inspect centurion-verify-[0-9a-f]{32}_default$' "$docker_log" >/dev/null
if grep -F ' down --volumes --remove-orphans' "$docker_log" >/dev/null || grep -F ' create ' "$docker_log" >/dev/null; then
  echo "verification network collision touched collided or canonical resources" >&2
  exit 1
fi
TEST_CANDIDATE_NETWORK_COLLISION=0
: >"$docker_log"
if TEST_EXISTING_ID=fixture-existing TEST_CANDIDATE_VOLUME_COLLISION=1 \
    run_launcher up >"$tmp/volume-collision.out" 2>&1; then
  echo "verification volume collision unexpectedly succeeded" >&2
  exit 1
fi
TEST_CANDIDATE_VOLUME_COLLISION=0
grep -F 'already has Docker resources; refusing to touch them' "$tmp/volume-collision.out" >/dev/null
grep -E '^volume inspect centurion-verify-[0-9a-f]{32}_centuriond-db$' "$docker_log" >/dev/null
if grep -F ' down --volumes --remove-orphans' "$docker_log" >/dev/null || grep -F ' create ' "$docker_log" >/dev/null; then
  echo "verification volume collision touched collided or canonical resources" >&2
  exit 1
fi
rm "$prior_running"
echo "OK: partial-create cleanup failures preserve the prior stack and container/network/volume collisions fail independently"
TEST_TAG_IMAGE_ID=$image_id
TEST_CONTAINER_IMAGE=$image_id
TEST_EXISTING_ID=
TEST_CANDIDATE_IMAGE=$image_id
TEST_CANDIDATE_INSPECT_FAIL=0
TEST_PARTIAL_CREATE_FAIL=0
TEST_CANDIDATE_CLEANUP_FAIL=0

cp "$release/compose.yaml" "$tmp/compose.yaml"
printf '\n# tampered\n' >>"$release/compose.yaml"
: >"$docker_log"
if run_launcher status >"$tmp/digest.out" 2>&1; then
  echo "tampered immutable Compose asset unexpectedly passed" >&2
  exit 1
fi
grep -F 'does not match its recorded digest' "$tmp/digest.out" >/dev/null
test "$(wc -l <"$docker_log" | tr -d ' ')" = 1
grep -Fx 'compose version' "$docker_log" >/dev/null
cp "$tmp/compose.yaml" "$release/compose.yaml"
CENTURION_RELEASE=$release python3 - <<'PY'
import hashlib, json, os, pathlib
release = pathlib.Path(os.environ["CENTURION_RELEASE"])
document = json.loads((release / "release-digests.json").read_text())
document["assets"]["compose.yaml"] = hashlib.sha256((release / "compose.yaml").read_bytes()).hexdigest()
(release / "release-digests.json").write_text(json.dumps(document, indent=2, sort_keys=True) + "\n")
PY
chmod 0644 "$release/release-digests.json"
echo "OK: immutable release tampering fails before any operational Docker command"

rm "$root/current"
ln -s 'releases/.' "$root/current"
if run_launcher status >"$tmp/current.out" 2>&1; then
  echo "malformed current selection unexpectedly passed" >&2
  exit 1
fi
grep -F 'must point directly to a revision child of releases' "$tmp/current.out" >/dev/null
rm "$root/current"
ln -s "releases/$revision" "$root/current"
mv "$root/cli-proxy-api/auth" "$root/cli-proxy-api/auth-real"
ln -s "$root/cli-proxy-api/auth-real" "$root/cli-proxy-api/auth"
if run_launcher status >"$tmp/auth-root.out" 2>&1; then
  echo "symlinked authentication bind root unexpectedly passed" >&2
  exit 1
fi
grep -F 'must be a real directory' "$tmp/auth-root.out" >/dev/null
rm "$root/cli-proxy-api/auth"
mv "$root/cli-proxy-api/auth-real" "$root/cli-proxy-api/auth"
echo "OK: current selection and persistent bind roots enforce no-follow boundaries"

mkdir "$root/cli-proxy-api/auth/nested"
chmod 0700 "$root/cli-proxy-api/auth/nested"
printf 'nested credential sentinel\n' >"$root/cli-proxy-api/auth/nested/account.json"
chmod 0644 "$root/cli-proxy-api/auth/nested/account.json"
if run_launcher status >"$tmp/auth-child-mode.out" 2>&1; then
  echo "unsafe nested authentication file mode unexpectedly passed startup" >&2
  exit 1
fi
grep -F 'must have mode 0600' "$tmp/auth-child-mode.out" >/dev/null
chmod 0600 "$root/cli-proxy-api/auth/nested/account.json"
mkdir "$root/cli-proxy-api/logs/nested"
chmod 0755 "$root/cli-proxy-api/logs/nested"
if run_launcher auth codex >"$tmp/log-child-mode.out" 2>&1; then
  echo "unsafe nested log directory mode unexpectedly reached authentication" >&2
  exit 1
fi
grep -F 'must have mode 0700' "$tmp/log-child-mode.out" >/dev/null
chmod 0700 "$root/cli-proxy-api/logs/nested"
ln -s "$tmp" "$root/cli-proxy-api/logs/nested/unsafe-link"
if run_launcher up >"$tmp/log-child-link.out" 2>&1; then
  echo "nested persistent-state symlink unexpectedly reached startup" >&2
  exit 1
fi
grep -F 'must be a regular file or real directory' "$tmp/log-child-link.out" >/dev/null
rm "$root/cli-proxy-api/logs/nested/unsafe-link"
echo "OK: up and auth recursively reject unsafe authentication/log descendants"

audit_dir=$tmp/audit
mkdir "$audit_dir"
cat >"$audit_dir/sitecustomize.py" <<'PY'
import os
import pathlib
import sys

def audit(event, arguments):
    if event == "open" and os.environ.get("TEST_FORBID_PROVIDER_OPEN") == "1":
        path = arguments[0]
        flags = arguments[2] if len(arguments) > 2 else -1
        if (isinstance(path, (str, bytes))
                and os.path.basename(os.fsdecode(path)) in {"provider.json", "account.json"}
                and isinstance(flags, int)):
            raise RuntimeError("test audit hook: raw provider credential was opened")
    marker = os.environ.get("TEST_PURGE_RACE_MARKER")
    state = os.environ.get("TEST_PURGE_RACE_STATE")
    if (event == "open" and marker and state and os.path.exists(marker)
            and arguments and arguments[0] == "auth"):
        os.unlink(marker)
        os.rename(state, state + "-detached")
        os.mkdir(state, 0o700)
        os.mkdir(os.path.join(state, "auth"), 0o700)
        os.mkdir(os.path.join(state, "logs"), 0o700)

sys.addaudithook(audit)
PY
PYTHONPATH=$audit_dir TEST_FORBID_PROVIDER_OPEN=1 run_launcher status
echo "OK: recursive startup validation inspects credential metadata without opening raw auth files"

if run_launcher purge-state --confirm wrong >"$tmp/purge-confirm.out" 2>&1; then
  echo "incorrect purge confirmation unexpectedly succeeded" >&2
  exit 1
fi
grep -F 'purge confirmation did not exactly match' "$tmp/purge-confirm.out" >/dev/null
test -f "$root/cli-proxy-api/auth/provider.json"
: >"$volume_state"
: >"$docker_log"
if TEST_VOLUME_LABEL=foreign run_launcher purge-state --confirm \
    'DELETE CENTURION AUTH LOGS AND DATABASE' >"$tmp/purge-label.out" 2>&1; then
  echo "foreign volume ownership labels unexpectedly passed purge" >&2
  exit 1
fi
grep -F 'Compose ownership labels do not match' "$tmp/purge-label.out" >/dev/null
test -f "$root/cli-proxy-api/auth/provider.json"
if grep -F ' down' "$docker_log" >/dev/null; then
  echo "foreign volume label check occurred after stack or host-state mutation" >&2
  exit 1
fi
TEST_VOLUME_LABEL=centuriond-db
: >"$docker_log"
run_launcher purge-state --confirm 'DELETE CENTURION AUTH LOGS AND DATABASE'
test ! -e "$root/cli-proxy-api/auth/provider.json"
test ! -e "$root/cli-proxy-api/logs/proxy.log"
test -f "$root/cli-proxy-api/config.yaml"
test ! -e "$volume_state"
grep -F 'volume rm centurion_centuriond-db' "$docker_log" >/dev/null
echo "OK: purge requires exact intent, preserves config, and deletes only named persistent state"

printf 'credential sentinel\n' >"$root/cli-proxy-api/auth/provider.json"
chmod 0600 "$root/cli-proxy-api/auth/provider.json"
ln -s "$tmp" "$root/cli-proxy-api/auth/unsafe-link"
if run_launcher purge-state --confirm 'DELETE CENTURION AUTH LOGS AND DATABASE' >"$tmp/purge-symlink.out" 2>&1; then
  echo "purge unexpectedly followed unsafe provider state" >&2
  exit 1
fi
grep -F 'must be a regular file or real directory' "$tmp/purge-symlink.out" >/dev/null
test -f "$root/cli-proxy-api/auth/provider.json"
rm "$root/cli-proxy-api/auth/unsafe-link"
echo "OK: destructive purge rejects unsafe authentication entries before deleting credentials"

rm -f "$root/cli-proxy-api/auth/provider.json"
printf 'credential sentinel\n' >"$root/cli-proxy-api/auth/provider.json"
chmod 0600 "$root/cli-proxy-api/auth/provider.json"
: >"$volume_state"
: >"$docker_log"
PYTHONPATH=$audit_dir TEST_FORBID_PROVIDER_OPEN=1 \
  run_launcher purge-state --confirm 'DELETE CENTURION AUTH LOGS AND DATABASE'
test ! -e "$root/cli-proxy-api/auth/provider.json"
echo "OK: purge deletes validated auth files by metadata and dirfd without opening credential contents"

printf 'credential sentinel\n' >"$root/cli-proxy-api/auth/provider.json"
chmod 0600 "$root/cli-proxy-api/auth/provider.json"
: >"$volume_state"
: >"$docker_log"
if PYTHONPATH=$audit_dir TEST_PURGE_RACE_MARKER=$after_down_marker \
    TEST_PURGE_RACE_STATE=$root/cli-proxy-api TEST_AFTER_DOWN_MARKER=$after_down_marker \
    run_launcher purge-state --confirm 'DELETE CENTURION AUTH LOGS AND DATABASE' \
      >"$tmp/purge-race.out" 2>&1; then
  echo "parent replacement during purge unexpectedly succeeded" >&2
  exit 1
fi
if ! grep -F 'install-root path component or persistent-state directory changed' "$tmp/purge-race.out" >/dev/null &&
   ! grep -F 'persistent-state component changed before purge' "$tmp/purge-race.out" >/dev/null; then
  cat "$tmp/purge-race.out" >&2
  exit 1
fi
test -f "$root/cli-proxy-api-detached/auth/provider.json"
test -d "$root/cli-proxy-api/auth"
test -e "$volume_state"
rm -rf "$root/cli-proxy-api"
mv "$root/cli-proxy-api-detached" "$root/cli-proxy-api"
echo "OK: purge detects parent replacement after shutdown and does not redirect deletion"

printf 'credential sentinel\n' >"$root/cli-proxy-api/auth/provider.json"
chmod 0600 "$root/cli-proxy-api/auth/provider.json"
: >"$volume_state"
: >"$docker_log"
detached=$home/.centurion-original
cat >"$tmp/replace-root.sh" <<EOF
#!/bin/sh
set -eu
mv '$root' '$detached'
mkdir '$root'
chmod 0700 '$root'
mkdir '$root/releases' '$root/cli-proxy-api'
chmod 0700 '$root/releases' '$root/cli-proxy-api'
mkdir '$root/cli-proxy-api/auth' '$root/cli-proxy-api/logs'
chmod 0700 '$root/cli-proxy-api/auth' '$root/cli-proxy-api/logs'
EOF
chmod 0755 "$tmp/replace-root.sh"
if TEST_AFTER_DOWN_COMMAND="$tmp/replace-root.sh" \
    run_launcher purge-state --confirm 'DELETE CENTURION AUTH LOGS AND DATABASE' \
      >"$tmp/purge-root-race.out" 2>&1; then
  echo "whole install-root replacement during purge unexpectedly succeeded" >&2
  exit 1
fi
grep -F 'install-root path component or persistent-state directory changed' "$tmp/purge-root-race.out" >/dev/null || {
  cat "$tmp/purge-root-race.out" >&2
  exit 1
}
test -f "$detached/cli-proxy-api/auth/provider.json"
test -d "$root/cli-proxy-api"
test -e "$volume_state"
rm -rf "$root"
mv "$detached" "$root"
echo "OK: purge detects whole install-root replacement without deleting either tree"

echo "All 19 installed stack launcher checks passed"
