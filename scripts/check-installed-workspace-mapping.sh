#!/bin/sh
set -eu

repo_root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
tmp_unresolved=$(mktemp -d "${TMPDIR:-/tmp}/centurion-workspace-mapping.XXXXXX")
tmp=$(CDPATH= cd -- "$tmp_unresolved" && pwd -P)
trap 'rm -rf "$tmp"' EXIT HUP INT TERM
home=$tmp/home
root=$home/.centurion
revision=0123456789abcdef0123456789abcdef01234567
release=$root/releases/$revision
fake_bin=$tmp/bin
docker_log=$tmp/docker.log
client_log=$tmp/client.log
client_state=$tmp/client-state.json
image_id=sha256:aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa
image_tag=centuriond:local-$revision

mkdir -p "$release/bin" "$release/lib" "$root/cli-proxy-api/auth" \
  "$root/cli-proxy-api/logs" "$fake_bin" "$home"
chmod 0700 "$home" "$root" "$root/releases" "$release" "$root/cli-proxy-api" \
  "$root/cli-proxy-api/auth" "$root/cli-proxy-api/logs"
chmod 0755 "$release/bin" "$release/lib"
cp "$repo_root/packaging/installed/centurion-stack" "$release/bin/centurion-stack"
cp "$repo_root/packaging/installed/compose.yaml" "$release/compose.yaml"
cp "$repo_root/packaging/installed/compose.remote-tls.yaml" "$release/compose.remote-tls.yaml"
cp "$repo_root/packaging/installed/cli-proxy-api-config.yaml" "$root/cli-proxy-api/config.yaml"
printf '{}\n' >"$root/config"
printf '%064d\n' 0 >"$root/token"
printf '%s\n' '{"schema":1,"remote":{"enabled":false}}' >"$root/service-plane.json"
: >"$root/service-plane-trust-roots.pem"
: >"$root/service-plane-certificate.pem"
: >"$root/service-plane-private-key.pem"
chmod 0600 "$root/config" "$root/token" "$root/service-plane.json" \
  "$root/service-plane-trust-roots.pem" "$root/service-plane-certificate.pem" \
  "$root/service-plane-private-key.pem" "$root/cli-proxy-api/config.yaml"
ln -s "releases/$revision" "$root/current"
ln -s current/bin "$root/bin"

cat >"$release/bin/centurion" <<'EOF'
#!/usr/bin/env python3
import json
import os
import pathlib
import sys

arguments = sys.argv[1:]
with open(os.environ["TEST_CLIENT_LOG"], "a", encoding="utf-8") as log:
    log.write(" ".join(arguments) + "\n")
if os.environ.get("CENTURION_STACK_AUTHORITY") != "1":
    raise SystemExit(91)

def value(flag, default=None):
    try:
        return arguments[arguments.index(flag) + 1]
    except (ValueError, IndexError):
        return default

verb = "register" if "register" in arguments else "unregister"
identity = value("--id", "")
request_id = value("--request-id", "")
expected_revision = int(value("--revision", "1"))
if verb == "unregister" and os.environ.get("TEST_REMOVE_FENCE_FAIL", "0") == "1":
    print("workspace remains selected or has an active turn", file=sys.stderr)
    raise SystemExit(4)
if verb == "register":
    fail_once = os.environ.get("TEST_REGISTER_FAIL_ONCE", "")
    if fail_once and not pathlib.Path(fail_once).exists():
        pathlib.Path(fail_once).touch()
        print("registration failed once", file=sys.stderr)
        raise SystemExit(7)
    if os.environ.get("TEST_REGISTER_FAIL", "0") == "1":
        print("registration failed", file=sys.stderr)
        raise SystemExit(7)

state_path = pathlib.Path(os.environ["TEST_CLIENT_STATE"])
state = json.loads(state_path.read_text()) if state_path.exists() else {"workspaces": {}, "requests": {}}
if request_id in state["requests"]:
    print(state["requests"][request_id], end="")
    raise SystemExit(0)
record = state["workspaces"].get(identity)
if verb == "register":
    if record is None:
        record = {"revision": 1, "active": True}
    elif not record["active"]:
        record = {"revision": record["revision"] + 1, "active": True}
    state["workspaces"][identity] = record
    status = "ACTIVE"
else:
    if record is not None and (not record["active"] or record["revision"] != expected_revision):
        print(f"stale unregister revision {expected_revision}", file=sys.stderr)
        raise SystemExit(9)
    if record is None:
        record = {"revision": expected_revision, "active": False}
    else:
        record["active"] = False
    state["workspaces"][identity] = record
    status = "DISABLED"
response = (f"workspace_id: {identity}\nrevision: {record['revision']}\n"
            f"status: WORKSPACE_STATUS_{status}\n"
            "registration_mode: WORKSPACE_REGISTRATION_MODE_INSTALLED_STACK\n"
            "mount_mode: WORKSPACE_MOUNT_MODE_READ_WRITE\n")
state["requests"][request_id] = response
state_path.write_text(json.dumps(state, sort_keys=True) + "\n")
print(response, end="")
EOF

cat >"$fake_bin/uname" <<'EOF'
#!/bin/sh
echo Darwin
EOF
cat >"$fake_bin/id" <<'EOF'
#!/bin/sh
case ${1:-} in -u) echo 501 ;; -g) echo 20 ;; *) exit 2 ;; esac
EOF
cat >"$fake_bin/docker" <<'EOF'
#!/bin/sh
set -eu
printf '%s\n' "$*" >>"${TEST_DOCKER_LOG:?}"
case "${1:-} ${2:-}" in
  'compose version') exit 0 ;;
  'image inspect') printf '%s\n' "${TEST_IMAGE_ID:?}"; exit 0 ;;
  'inspect --format')
    case $* in
      *State.Health.Status*)
        if [ -n "${TEST_HEALTH_FAIL_ONCE:-}" ] && [ ! -e "$TEST_HEALTH_FAIL_ONCE" ]; then
          : >"$TEST_HEALTH_FAIL_ONCE"; echo unhealthy
        else
          echo "${TEST_HEALTH:-healthy}"
        fi ;;
      *) echo "${TEST_IMAGE_ID:?}" ;;
    esac
    exit 0 ;;
esac
case $* in
  *' config --format json')
    TEST_ROOT=${TEST_ROOT:?} TEST_BAD_MODEL=${TEST_BAD_MODEL:-0} python3 - <<'PY'
import json, os, pathlib
root = pathlib.Path(os.environ['TEST_ROOT'])
document = json.loads((root / 'workspaces/mappings.json').read_text())
volumes = []
for item in document['mappings']:
    source = item['source'] + ('-wrong' if os.environ['TEST_BAD_MODEL'] == '1'
                               and item['source'] == os.environ.get('TEST_BAD_SOURCE') else '')
    volumes.append({'type': 'bind', 'source': source, 'target': item['target'], 'read_only': False})
print(json.dumps({'services': {'centuriond': {'volumes': volumes}}}, ensure_ascii=False))
PY
    ;;
  *' ps --all --quiet centuriond') echo daemon-fixture ;;
  *' up --detach --no-deps --force-recreate centuriond')
    if [ -n "${TEST_RECREATE_FAIL_ONCE:-}" ] && [ ! -e "$TEST_RECREATE_FAIL_ONCE" ]; then
      : >"$TEST_RECREATE_FAIL_ONCE"; exit 8
    fi
    [ "${TEST_RECREATE_FAIL:-0}" = 0 ] || exit 8
    ;;
  *) exit 0 ;;
esac
EOF
chmod 0755 "$release/bin/centurion" "$release/bin/centurion-stack" "$fake_bin/uname" "$fake_bin/id" "$fake_bin/docker"
chmod 0644 "$release/compose.yaml" "$release/compose.remote-tls.yaml"

cat >"$release/release.env" <<EOF
CENTURION_RELEASE_REVISION=$revision
CENTURIOND_IMAGE_ID=$image_id
CENTURIOND_IMAGE_TAG=$image_tag
EOF
cat >"$release/release.json" <<EOF
{"schema":1,"revision":"$revision","host_platform":"darwin","daemon_image_id":"$image_id","daemon_image_tag":"$image_tag"}
EOF
chmod 0644 "$release/release.env" "$release/release.json"
CENTURION_RELEASE=$release python3 - <<'PY'
import hashlib, json, os, pathlib
release = pathlib.Path(os.environ['CENTURION_RELEASE'])
assets = {p.relative_to(release).as_posix(): hashlib.sha256(p.read_bytes()).hexdigest()
          for p in release.rglob('*') if p.is_file()}
(release / 'release-digests.json').write_text(json.dumps(
    {'schema': 1, 'directories': ['bin', 'lib'], 'assets': assets}, sort_keys=True) + '\n')
PY
chmod 0644 "$release/release-digests.json"

launcher=$release/bin/centurion-stack
run_launcher() {
  HOME=$home PATH="$fake_bin:$PATH" TEST_ROOT=$root TEST_DOCKER_LOG=$docker_log \
    TEST_CLIENT_LOG=$client_log TEST_CLIENT_STATE=$client_state TEST_IMAGE_ID=$image_id TEST_BAD_MODEL=${TEST_BAD_MODEL:-0} \
    TEST_BAD_SOURCE=${TEST_BAD_SOURCE:-} \
    TEST_HEALTH=${TEST_HEALTH:-healthy} TEST_RECREATE_FAIL=${TEST_RECREATE_FAIL:-0} \
    TEST_RECREATE_FAIL_ONCE=${TEST_RECREATE_FAIL_ONCE:-} \
    TEST_HEALTH_FAIL_ONCE=${TEST_HEALTH_FAIL_ONCE:-} \
    TEST_REGISTER_FAIL=${TEST_REGISTER_FAIL:-0} TEST_REGISTER_FAIL_ONCE=${TEST_REGISTER_FAIL_ONCE:-} \
    TEST_REMOVE_FENCE_FAIL=${TEST_REMOVE_FENCE_FAIL:-0} \
    "$launcher" "$@"
}

file_mode() {
  mode=$(stat -f '%Lp' "$1" 2>/dev/null || :)
  case $mode in
    ''|*[!0-7]*) stat -c '%a' "$1" ;;
    *) printf '%s\n' "$mode" ;;
  esac
}

hostile_root=$tmp/' leading - space:quote" dollar${value} back\slash Ω'
mkdir "$hostile_root"
: >"$docker_log"; : >"$client_log"
run_launcher workspace add "$hostile_root" --name 'Hostile workspace' >"$tmp/add.out"
workspace_id=$(sed -n 's/^workspace_id: //p' "$tmp/add.out")
case $workspace_id in ????????-????-7???-[89ab]???-????????????) ;; *) exit 1 ;; esac
test "$(file_mode "$root/workspaces")" = 700
for file in mappings.json compose.json last-outcome.json; do
  test "$(file_mode "$root/workspaces/$file")" = 600
done
test ! -e "$root/workspaces/operation.json"
ROOT=$root SOURCE=$hostile_root ID=$workspace_id python3 - <<'PY'
import json, os, pathlib
root = pathlib.Path(os.environ['ROOT'])
mapping = json.loads((root / 'workspaces/mappings.json').read_text())
assert mapping['mappings'] == [{'display_name': 'Hostile workspace', 'revision': 1,
    'source': os.environ['SOURCE'], 'target': f"/workspaces/{os.environ['ID']}",
    'workspace_id': os.environ['ID']}]
override = json.loads((root / 'workspaces/compose.json').read_text())
volume = override['services']['centuriond']['volumes'][0]
assert volume == {'bind': {'create_host_path': False}, 'read_only': False,
                  'source': os.environ['SOURCE'], 'target': f"/workspaces/{os.environ['ID']}",
                  'type': 'bind'}
PY
grep -F -- '--file '"$root/workspaces/compose.json" "$docker_log" >/dev/null
grep -F 'up --detach --no-deps --force-recreate centuriond' "$docker_log" >/dev/null
echo 'OK: hostile canonical paths remain structured read/write Compose data with owner-only state'

cp "$root/workspaces/mappings.json" "$tmp/mappings.valid"
ROOT=$root python3 - <<'PY'
import json, os, pathlib
path = pathlib.Path(os.environ['ROOT']) / 'workspaces/mappings.json'
document = json.loads(path.read_text())
document['mappings'].append(dict(document['mappings'][0]))
path.write_text(json.dumps(document) + '\n'); path.chmod(0o600)
PY
: >"$docker_log"
if run_launcher workspace add "$hostile_root" >"$tmp/duplicate.out" 2>&1; then exit 1; fi
grep -F 'duplicate identity, source, or target' "$tmp/duplicate.out" >/dev/null
! grep -E ' config --format json| up --detach' "$docker_log" >/dev/null
cp "$tmp/mappings.valid" "$root/workspaces/mappings.json"; chmod 0600 "$root/workspaces/mappings.json"
ROOT=$root python3 - <<'PY'
import json, os, pathlib
path = pathlib.Path(os.environ['ROOT']) / 'workspaces/mappings.json'
document = json.loads(path.read_text())
document['mappings'][0]['source'] += '\0suffix'
path.write_text(json.dumps(document) + '\n'); path.chmod(0o600)
PY
: >"$docker_log"
if run_launcher workspace remove "$workspace_id" >"$tmp/nul.out" 2>&1; then exit 1; fi
grep -F 'mapping source or target is invalid' "$tmp/nul.out" >/dev/null
! grep -E ' config --format json| up --detach' "$docker_log" >/dev/null
cp "$tmp/mappings.valid" "$root/workspaces/mappings.json"; chmod 0600 "$root/workspaces/mappings.json"
echo 'OK: duplicate mappings and encoded NUL data fail before operational Compose'

second_root=$tmp/'newline
workspace'
mkdir "$second_root"
run_launcher workspace add "$second_root" >/dev/null
ROOT=$root python3 - <<'PY'
import json, os, pathlib
entries = json.loads((pathlib.Path(os.environ['ROOT']) / 'workspaces/mappings.json').read_text())['mappings']
assert entries == sorted(entries, key=lambda item: item['workspace_id'])
assert len(entries) == 2
PY
echo 'OK: mappings are deterministic and newline paths round-trip without shell evaluation'

before=$(cksum <"$root/workspaces/mappings.json")
TEST_BAD_MODEL=1
TEST_BAD_SOURCE=$tmp
if run_launcher workspace add "$tmp" >"$tmp/bad-model.out" 2>&1; then exit 1; fi
unset TEST_BAD_MODEL
unset TEST_BAD_SOURCE
after=$(cksum <"$root/workspaces/mappings.json")
test "$before" = "$after"
grep -F 'compensation restored the prior mapping, daemon, and registry state' "$tmp/bad-model.out" >/dev/null
ROOT=$root python3 - <<'PY'
import json, os, pathlib
outcome = json.loads((pathlib.Path(os.environ['ROOT']) / 'workspaces/last-outcome.json').read_text())
assert outcome['primary'] == 'resolved Compose validation failed before daemon recreation'
assert outcome['compensation'] == 'restored'
PY
echo 'OK: resolved-model mismatch fails dry and restores the exact prior mapping'

register_failure_root=$tmp/register-failure
mkdir "$register_failure_root"
before=$(cksum <"$root/workspaces/mappings.json")
TEST_REGISTER_FAIL=1
if run_launcher workspace add "$register_failure_root" >"$tmp/register-failure.out" 2>&1; then exit 1; fi
unset TEST_REGISTER_FAIL
test "$before" = "$(cksum <"$root/workspaces/mappings.json")"
grep -F 'compensation restored the prior mapping, daemon, and registry state' "$tmp/register-failure.out" >/dev/null
grep -F 'workspace unregister' "$client_log" >/dev/null
echo 'OK: registration failure compensates the registry and exact prior running mapping'

repeated_root=$tmp/repeated-completed-add
mkdir "$repeated_root"
run_launcher workspace add "$repeated_root" >"$tmp/repeated-add.out"
repeated_id=$(sed -n 's/^workspace_id: //p' "$tmp/repeated-add.out")
TEST_REGISTER_FAIL_ONCE=$tmp/repeated-register-failed-once
if run_launcher workspace add "$repeated_root" >"$tmp/repeated-add-failure.out" 2>&1; then exit 1; fi
unset TEST_REGISTER_FAIL_ONCE
grep -F 'compensation restored the prior mapping, daemon, and registry state' "$tmp/repeated-add-failure.out" >/dev/null
ROOT=$root STATE=$client_state ID=$repeated_id python3 - <<'PY'
import json, os, pathlib
root = pathlib.Path(os.environ['ROOT']) / 'workspaces'
entry = next(item for item in json.loads((root / 'mappings.json').read_text())['mappings']
             if item['workspace_id'] == os.environ['ID'])
registry = json.loads(pathlib.Path(os.environ['STATE']).read_text())['workspaces'][os.environ['ID']]
outcome = json.loads((root / 'last-outcome.json').read_text())
assert entry['revision'] == 1
assert registry == {'active': True, 'revision': 1}
assert outcome['primary'] == 'daemon workspace registration failed'
assert outcome['compensation'] == 'restored'
assert outcome['compensation_registration']['revision'] == 1
PY
run_launcher workspace remove "$repeated_id" >"$tmp/repeated-remove.out"
grep -F 'revision: 1' "$tmp/repeated-remove.out" >/dev/null
echo 'OK: repeated completed add failure preserves the prior active registration and subsequent removal succeeds'

readiness_root=$tmp/readiness-failure
mkdir "$readiness_root"
before=$(cksum <"$root/workspaces/mappings.json")
TEST_HEALTH_FAIL_ONCE=$tmp/health-failed-once
if run_launcher workspace add "$readiness_root" >"$tmp/readiness-failure.out" 2>&1; then exit 1; fi
unset TEST_HEALTH_FAIL_ONCE
test "$before" = "$(cksum <"$root/workspaces/mappings.json")"
grep -F 'compensation restored the prior mapping, daemon, and registry state' "$tmp/readiness-failure.out" >/dev/null
echo 'OK: readiness failure recreates and restores the exact prior healthy model'

prepared_root=$tmp/prepared-resume
mkdir "$prepared_root"
ROOT=$root SOURCE=$prepared_root python3 - <<'PY'
import json, os, pathlib
root = pathlib.Path(os.environ['ROOT']) / 'workspaces'
prior = json.loads((root / 'mappings.json').read_text())
identity = '019f0000-0000-7000-8000-000000000121'
entry = {'workspace_id': identity, 'source': os.environ['SOURCE'],
         'target': f'/workspaces/{identity}', 'revision': 1}
desired = {'schema': 1, 'mappings': sorted(prior['mappings'] + [entry],
                                           key=lambda item: item['workspace_id'])}
operation = {'schema': 1, 'operation': 'add', 'phase': 'prepared',
             'workspace_id': identity, 'request_id': '019f0000-0000-7000-8000-000000000122',
             'source': entry['source'], 'target': entry['target'],
             'display_name': None, 'prior': prior, 'desired': desired,
             'prior_registration': {'state': 'absent'}}
path = root / 'operation.json'
path.write_text(json.dumps(operation, ensure_ascii=False, indent=2, sort_keys=True) + '\n')
path.chmod(0o600)
PY
run_launcher workspace add "$prepared_root" >"$tmp/prepared-resumed.out"
grep -F 'workspace_id: 019f0000-0000-7000-8000-000000000121' "$tmp/prepared-resumed.out" >/dev/null
echo 'OK: prepared add journal materializes both mapping projections before operational Compose'

split_root=$tmp/split-projection-resume
mkdir "$split_root"
ROOT=$root SOURCE=$split_root python3 - <<'PY'
import json, os, pathlib
root = pathlib.Path(os.environ['ROOT']) / 'workspaces'
prior = json.loads((root / 'mappings.json').read_text())
identity = '019f0000-0000-7000-8000-000000000125'
entry = {'workspace_id': identity, 'source': os.environ['SOURCE'],
         'target': f'/workspaces/{identity}', 'revision': 1}
desired = {'schema': 1, 'mappings': sorted(prior['mappings'] + [entry],
                                           key=lambda item: item['workspace_id'])}
operation = {'schema': 1, 'operation': 'add', 'phase': 'prepared',
             'workspace_id': identity, 'request_id': '019f0000-0000-7000-8000-000000000126',
             'source': entry['source'], 'target': entry['target'],
             'display_name': None, 'prior': prior, 'desired': desired,
             'prior_registration': {'state': 'absent'}}
(root / 'mappings.json').write_text(json.dumps(desired, ensure_ascii=False, indent=2, sort_keys=True) + '\n')
(root / 'mappings.json').chmod(0o600)
(root / 'operation.json').write_text(json.dumps(operation, ensure_ascii=False, indent=2, sort_keys=True) + '\n')
(root / 'operation.json').chmod(0o600)
PY
run_launcher workspace add "$split_root" >"$tmp/split-resumed.out"
ROOT=$root SOURCE=$split_root python3 - <<'PY'
import json, os, pathlib
root = pathlib.Path(os.environ['ROOT']) / 'workspaces'
mapping = json.loads((root / 'mappings.json').read_text())
model = json.loads((root / 'compose.json').read_text())
entry = next(item for item in mapping['mappings'] if item['source'] == os.environ['SOURCE'])
volume = next(item for item in model['services']['centuriond']['volumes']
              if item['target'] == entry['target'])
assert volume['source'] == entry['source'] and volume['read_only'] is False
PY
echo 'OK: split mappings/compose crash converges both projections to the journal desired state'

resume_root=$tmp/interrupted-resume
mkdir "$resume_root"
ROOT=$root SOURCE=$resume_root python3 - <<'PY'
import json, os, pathlib
root = pathlib.Path(os.environ['ROOT']) / 'workspaces'
prior = json.loads((root / 'mappings.json').read_text())
identity = '019f0000-0000-7000-8000-000000000123'
request = '019f0000-0000-7000-8000-000000000124'
entry = {'workspace_id': identity, 'source': os.environ['SOURCE'],
         'target': f'/workspaces/{identity}', 'revision': 1}
desired = {'schema': 1, 'mappings': sorted(prior['mappings'] + [entry],
                                           key=lambda item: item['workspace_id'])}
operation = {'schema': 1, 'operation': 'add', 'phase': 'mapping_staged',
             'workspace_id': identity, 'request_id': request,
             'source': entry['source'], 'target': entry['target'],
             'display_name': None, 'prior': prior, 'desired': desired,
             'prior_registration': {'state': 'absent'}}
volumes = [{'type': 'bind', 'source': item['source'], 'target': item['target'],
            'read_only': False, 'bind': {'create_host_path': False}}
           for item in desired['mappings']]
for name, value in [('mappings.json', desired), ('compose.json', {'services': {'centuriond': {'volumes': volumes}}}),
                    ('operation.json', operation)]:
    path = root / name
    path.write_text(json.dumps(value, ensure_ascii=False, indent=2, sort_keys=True) + '\n')
    path.chmod(0o600)
PY
resumed_id=019f0000-0000-7000-8000-000000000123
run_launcher workspace add "$resume_root" >"$tmp/resumed.out"
grep -F "workspace_id: $resumed_id" "$tmp/resumed.out" >/dev/null
test ! -e "$root/workspaces/operation.json"
echo 'OK: interruption leaves a durable journal and the identical add resumes one identity'

compensation_root=$tmp/remove-reactivation-revision
mkdir "$compensation_root"
run_launcher workspace add "$compensation_root" >"$tmp/compensation-add.out"
compensation_id=$(sed -n 's/^workspace_id: //p' "$tmp/compensation-add.out")
TEST_RECREATE_FAIL_ONCE=$tmp/remove-recreate-failed-once
if run_launcher workspace remove "$compensation_id" >"$tmp/remove-compensated.out" 2>&1; then exit 1; fi
unset TEST_RECREATE_FAIL_ONCE
grep -F 'compensation restored the prior mapping, daemon, and registry state' "$tmp/remove-compensated.out" >/dev/null
ROOT=$root ID=$compensation_id python3 - <<'PY'
import json, os, pathlib
root = pathlib.Path(os.environ['ROOT']) / 'workspaces'
entry = next(item for item in json.loads((root / 'mappings.json').read_text())['mappings']
             if item['workspace_id'] == os.environ['ID'])
outcome = json.loads((root / 'last-outcome.json').read_text())
assert entry['revision'] == 2
assert outcome['primary'] == 'daemon recreation or readiness failed during workspace removal'
assert outcome['compensation'] == 'restored'
assert outcome['compensation_registration']['revision'] == 2
assert f"workspace_id: {os.environ['ID']}" in outcome['compensation_registration']['response']
PY
run_launcher workspace remove "$compensation_id" >"$tmp/remove-after-compensation.out"
grep -F 'revision: 2' "$tmp/remove-after-compensation.out" >/dev/null
echo 'OK: compensated reactivation persists its advanced revision and the next removal succeeds'

mkdir -m 0700 "$root/.workspace.lock"
printf '%s\n' "$$" >"$root/.workspace.lock/pid"
: >"$docker_log"
if run_launcher workspace remove "$workspace_id" >"$tmp/concurrent.out" 2>&1; then exit 1; fi
grep -F 'another workspace lifecycle owns' "$tmp/concurrent.out" >/dev/null
! grep -E ' config --format json| up --detach| ps --all --quiet' "$docker_log" >/dev/null
rm "$root/.workspace.lock/pid"; rmdir "$root/.workspace.lock"
echo 'OK: a live concurrent owner is rejected before Docker or mapping access'

before=$(cksum <"$root/workspaces/mappings.json")
: >"$docker_log"
TEST_REMOVE_FENCE_FAIL=1
if run_launcher workspace remove "$workspace_id" >"$tmp/fence.out" 2>&1; then exit 1; fi
unset TEST_REMOVE_FENCE_FAIL
test "$before" = "$(cksum <"$root/workspaces/mappings.json")"
test ! -s "$docker_log" || ! grep -F 'up --detach --no-deps --force-recreate centuriond' "$docker_log" >/dev/null
echo 'OK: active-selection removal fence fails before mount mutation or daemon recreation'

run_launcher workspace remove "$workspace_id" >/dev/null
ROOT=$root ID=$workspace_id python3 - <<'PY'
import json, os, pathlib
entries = json.loads((pathlib.Path(os.environ['ROOT']) / 'workspaces/mappings.json').read_text())['mappings']
assert all(item['workspace_id'] != os.environ['ID'] for item in entries)
PY
echo 'OK: idle removal disables first, recreates only centuriond, and finalizes the mapping'
echo 'All installed workspace mapping checks passed'
