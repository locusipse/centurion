#!/bin/sh

# Exercise the installed distribution as one transaction. Unlike the focused
# suites, this scenario never constructs a release by hand: the real installer
# publishes it and only its installed launcher is subsequently invoked.
set -eu

repo_root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
tmp_unresolved=$(mktemp -d "${TMPDIR:-/tmp}/centurion-installed-integration.XXXXXX")
tmp=$(CDPATH= cd -- "$tmp_unresolved" && pwd -P)
trap 'chmod -R u+rwX "$tmp" 2>/dev/null || :; rm -rf "$tmp"' EXIT HUP INT TERM

home=$tmp/home
install_root=$home/.centurion
fixture=$tmp/source-checkout
fake_bin=$tmp/fake-bin
engine_state=$tmp/engine.json
engine_log=$tmp/engine.log
revision_one=1111111111111111111111111111111111111111
revision_two=2222222222222222222222222222222222222222
image_one=sha256:aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa
image_two=sha256:bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb

fail() { echo "installed integration check error: $*" >&2; exit 1; }

mkdir -p "$home" "$fake_bin"
chmod 0700 "$home"
printf '{"images":{},"containers":{},"proxy_exists":false,"proxy_running":false,"auth":null,"volume":false,"next_container_generation":1}\n' >"$engine_state"
: >"$engine_log"

cat >"$fake_bin/git" <<'EOF'
#!/bin/sh
case "$*" in
  *rev-parse*) printf '%s\n' "${TEST_REVISION:?}" ;;
  *status*) : ;;
  *) echo "unexpected fake git invocation: $*" >&2; exit 2 ;;
esac
EOF

cat >"$fake_bin/cmake" <<'EOF'
#!/bin/sh
set -eu
case "$*" in
  *--build*)
    mkdir -p build/release/bin
    cat >build/release/bin/centurion <<'CLI'
#!/bin/sh
case "${1:-}" in
  --help) exit 0 ;;
  repl) echo 'usage: centurion repl [--config-dir <path>] [--session <id>]' >&2 ;;
  tui) echo 'usage: centurion tui [--config-dir <path>] [--session <id>]' >&2 ;;
  *) echo "centurion integration fixture" ;;
esac
exit 2
CLI
    chmod 0755 build/release/bin/centurion
    ;;
esac
EOF

cat >"$fake_bin/docker" <<'PY'
#!/usr/bin/env python3
import json
import os
import pathlib
import sys

state_path = pathlib.Path(os.environ["TEST_ENGINE_STATE"])
log_path = pathlib.Path(os.environ["TEST_ENGINE_LOG"])
root = pathlib.Path(os.environ.get("CENTURION_INSTALL_ROOT", os.environ["TEST_INSTALL_ROOT"]))
expected_root = pathlib.Path(os.environ["TEST_INSTALL_ROOT"])
if root != expected_root:
    raise SystemExit(f"fake engine refused non-fixture install root {root}")

args = sys.argv[1:]
with log_path.open("a", encoding="utf-8") as log:
    log.write(" ".join(args) + "\n")
state = json.loads(state_path.read_text(encoding="utf-8"))

def save():
    state_path.write_text(json.dumps(state, sort_keys=True) + "\n", encoding="utf-8")

def image_for(reference):
    if reference.startswith("sha256:") and reference in state["images"].values():
        return reference
    return state["images"].get(reference)

def create_container(project, running):
    generation = state["next_container_generation"]
    state["next_container_generation"] = generation + 1
    state["containers"][project] = {
        "id": f"{project}-centuriond-{generation}",
        "generation": generation,
        "image": os.environ["CENTURIOND_IMAGE_ID"],
        "revision": os.environ["CENTURION_RELEASE_REVISION"],
        "running": running,
    }

if args[:2] == ["compose", "version"]:
    raise SystemExit(0)
if args[:2] == ["build", "--file"]:
    tag = args[args.index("--tag") + 1]
    state["images"][tag] = os.environ["TEST_BUILD_IMAGE_ID"]
    save(); raise SystemExit(0)
if args[:2] == ["image", "inspect"]:
    value = image_for(args[-1])
    if not value: raise SystemExit(1)
    if any("io.centurion.capability.console.command-catalog" in argument for argument in args):
        print(9)
    elif any("io.centurion.capability.console" in argument for argument in args):
        print(1)
    else:
        print(value)
    raise SystemExit(0)
if args[:2] == ["image", "tag"]:
    value = image_for(args[2])
    if not value: raise SystemExit(1)
    state["images"][args[3]] = value
    save(); raise SystemExit(0)
if args[:2] == ["image", "rm"]:
    state["images"].pop(args[-1], None)
    save(); raise SystemExit(0)
if args[:2] == ["rm", "--force"]:
    if state.get("auth") and args[-1] == state["auth"]["id"]:
        state["auth"] = None; save(); raise SystemExit(0)
    raise SystemExit(1)
if args[:2] == ["logs", "--follow"]:
    if not state.get("auth") or args[-1] != state["auth"]["id"]: raise SystemExit(1)
    print(state["auth"]["url"]); raise SystemExit(0)
if args and args[0] == "wait":
    if not state.get("auth") or args[-1] != state["auth"]["id"]: raise SystemExit(1)
    print(0); raise SystemExit(0)
if args and args[0] == "inspect":
    target = args[-1]
    if target == "centurion-centurion-cli-proxy-api-1":
        if state.get("auth"): print(state["auth"]["id"]); raise SystemExit(0)
        if state["proxy_exists"]: print("fixture-proxy"); raise SystemExit(0)
        raise SystemExit(1)
    if target == "fixture-proxy":
        print("fixture-proxy centurion centurion-cli-proxy-api False "); raise SystemExit(0)
    if state.get("auth") and target == state["auth"]["id"]:
        auth = state["auth"]
        print(f'{auth["id"]} centurion centurion-cli-proxy-api True {auth["nonce"]}')
        raise SystemExit(0)
    container = state["containers"].get(target)
    if container is None:
        container = next((item for item in state["containers"].values()
                          if item["id"] == target), None)
    if container is None: raise SystemExit(1)
    joined = " ".join(args)
    if ".Image" in joined: print(container["image"])
    elif "io.centurion.release.revision" in joined: print(container["revision"])
    elif "io.centurion.release.daemon-image-id" in joined: print(container["image"])
    raise SystemExit(0)
if args[:2] == ["network", "inspect"]: raise SystemExit(1)
if args[:2] == ["volume", "inspect"]:
    if args[-1] != "centurion_centuriond-db" or not state["volume"]:
        raise SystemExit(1)
    joined = " ".join(args)
    if "com.docker.compose.project" in joined: print("centurion")
    elif "com.docker.compose.volume" in joined: print("centuriond-db")
    raise SystemExit(0)
if args[:2] == ["volume", "rm"]:
    if args[-1] != "centurion_centuriond-db": raise SystemExit(2)
    state["volume"] = False
    save(); raise SystemExit(0)
if not args or args[0] != "compose":
    raise SystemExit(f"unexpected fake engine invocation: {' '.join(args)}")

project = args[args.index("--project-name") + 1] if "--project-name" in args else "centurion"
commands = {"up", "down", "ps", "create", "start", "restart", "stop", "rm", "run", "logs"}
command_index = next((index for index, value in enumerate(args) if value in commands), None)
if command_index is None:
    raise SystemExit(f"unexpected fake compose invocation: {' '.join(args)}")
command = args[command_index]
tail = args[command_index + 1:]

if command == "up":
    container = state["containers"].get(project)
    force_recreate = "--force-recreate" in tail
    desired_matches = (container is not None
                       and container["image"] == os.environ["CENTURIOND_IMAGE_ID"]
                       and container["revision"] == os.environ["CENTURION_RELEASE_REVISION"])
    if force_recreate or not desired_matches:
        create_container(project, "--no-start" not in tail)
    elif "--no-start" not in tail:
        container["running"] = True
elif command == "ps":
    if tail and tail[-1] == "centurion-cli-proxy-api":
        if "--quiet" in tail and state["proxy_exists"]:
            if "--all" in tail or state["proxy_running"]: print("fixture-proxy")
    else:
        container = state["containers"].get(project)
        if "--quiet" in tail and container: print(container["id"])
        elif "--quiet" not in tail: print("running" if container and container["running"] else "stopped")
elif command == "down":
    state["containers"].pop(project, None)
    state["proxy_exists"] = False
    state["proxy_running"] = False
elif command == "create":
    if "centurion-cli-proxy-api" in tail:
        state["proxy_exists"] = True
        state["proxy_running"] = False
    else:
        container = state["containers"].get(project)
        desired_matches = (container is not None
                           and container["image"] == os.environ["CENTURIOND_IMAGE_ID"]
                           and container["revision"] == os.environ["CENTURION_RELEASE_REVISION"])
        if "--force-recreate" in tail or not desired_matches:
            create_container(project, False)
        if project == "centurion": state["volume"] = True
elif command in {"start", "restart"} and project == "centurion":
    state["proxy_exists"] = True
    state["proxy_running"] = True
    if project in state["containers"]:
        if os.environ.get("TEST_FORCE_CANONICAL_RECREATE_ON_START") == "1":
            create_container(project, True)
        else:
            state["containers"][project]["running"] = True
    logs = root / "cli-proxy-api" / "logs"
    logs.mkdir(mode=0o700, parents=True, exist_ok=True)
    marker = logs / "engine.log"
    marker.write_text("provider lifecycle sentinel\n", encoding="utf-8")
    marker.chmod(0o600)
elif command == "stop" and "centurion-cli-proxy-api" in tail:
    state["proxy_running"] = False
elif command == "rm" and "centurion-cli-proxy-api" in tail:
    state["proxy_exists"] = False
    state["proxy_running"] = False
elif command == "run":
    if "-oauth-callback-port" in tail:
        raise SystemExit("authentication used the broken OAuth callback override")
    providers = {
        "--codex-login": ("1455", "/auth/callback"),
        "--claude-login": ("54545", "/callback"),
        "--antigravity-login": ("51121", "/oauth-callback"),
    }
    matches = [(flag, value) for flag, value in providers.items() if flag in tail]
    if len(matches) != 1:
        raise SystemExit("authentication did not select exactly one provider")
    port, path = matches[0][1]
    publication = f"127.0.0.1:{port}:{port}"
    if "--publish" not in tail or tail[tail.index("--publish") + 1] != publication:
        raise SystemExit("authentication published the wrong provider callback")
    auth = root / "cli-proxy-api" / "auth"
    auth.mkdir(mode=0o700, parents=True, exist_ok=True)
    marker = auth / "provider.json"
    marker.write_text('{"fixture":"authenticated"}\n', encoding="utf-8")
    marker.chmod(0o600)
    label = tail[tail.index("--label") + 1]
    nonce = label.removeprefix("io.centurion.auth.nonce=")
    state["auth"] = {"id": "fixture-auth", "nonce": nonce,
                     "url": f"http://localhost:{port}{path}"}
    print("fixture-auth")

save()
PY
chmod 0755 "$fake_bin/git" "$fake_bin/cmake" "$fake_bin/docker"

prepare_fixture() {
  rm -rf "$fixture"
  mkdir -p "$fixture/scripts" "$fixture/packaging/installed" "$fixture/docker"
  cp "$repo_root/scripts/install.sh" "$fixture/scripts/install.sh"
  cp "$repo_root/packaging/installed/compose.yaml" "$fixture/packaging/installed/compose.yaml"
  cp "$repo_root/packaging/installed/compose.remote-tls.yaml" "$fixture/packaging/installed/compose.remote-tls.yaml"
  cp "$repo_root/packaging/installed/cli-proxy-api-config.yaml" \
    "$fixture/packaging/installed/cli-proxy-api-config.yaml"
  cp "$repo_root/packaging/installed/centurion-stack" \
    "$fixture/packaging/installed/centurion-stack"
  : >"$fixture/docker/centuriond.Dockerfile"
  chmod 0755 "$fixture/scripts/install.sh" "$fixture/packaging/installed/centurion-stack"
}

install_revision() {
  revision=$1 image=$2
  prepare_fixture
  HOME=$home PATH="$fake_bin:$PATH" \
    TEST_REVISION=$revision TEST_BUILD_IMAGE_ID=$image \
    TEST_ENGINE_STATE=$engine_state TEST_ENGINE_LOG=$engine_log \
    TEST_INSTALL_ROOT=$install_root env -u CENTURION_INSTALL_ROOT \
    "$fixture/scripts/install.sh"
}

run_installed() {
  run_home=${TEST_RUN_HOME:-$home}
  run_install_root=${TEST_RUN_INSTALL_ROOT:-$install_root}
  run_engine_state=${TEST_RUN_ENGINE_STATE:-$engine_state}
  run_engine_log=${TEST_RUN_ENGINE_LOG:-$engine_log}
  if [ "$run_install_root" = "$run_home/.centurion" ]; then
    HOME=$run_home PATH="$fake_bin:$PATH" TEST_BUILD_IMAGE_ID=$image_two \
      TEST_ENGINE_STATE=$run_engine_state TEST_ENGINE_LOG=$run_engine_log \
      TEST_INSTALL_ROOT=$run_install_root env -u CENTURION_INSTALL_ROOT \
      "$run_install_root/current/bin/centurion-stack" "$@"
  else
    HOME=$run_home CENTURION_INSTALL_ROOT=$run_install_root PATH="$fake_bin:$PATH" \
      TEST_BUILD_IMAGE_ID=$image_two TEST_ENGINE_STATE=$run_engine_state \
      TEST_ENGINE_LOG=$run_engine_log TEST_INSTALL_ROOT=$run_install_root \
      "$run_install_root/current/bin/centurion-stack" "$@"
  fi
}

assert_state() {
  expected_config=$1
  test "$(cat "$install_root/cli-proxy-api/config.yaml")" = "$expected_config" ||
    fail "operator configuration did not survive the installed lifecycle"
  test "$(cat "$install_root/cli-proxy-api/auth/provider.json")" = \
    '{"fixture":"authenticated"}' || fail "provider authentication did not survive"
  test "$(cat "$install_root/cli-proxy-api/logs/engine.log")" = \
    'provider lifecycle sentinel' || fail "proxy logs did not survive"
  python3 - "$engine_state" <<'PY'
import json, pathlib, sys
assert json.loads(pathlib.Path(sys.argv[1]).read_text())["volume"] is True
PY
}

assert_revision_two_container() {
  python3 - "$engine_state" "$revision_two" "$image_two" <<'PY'
import json
import pathlib
import sys

state = json.loads(pathlib.Path(sys.argv[1]).read_text(encoding="utf-8"))
assert set(state["containers"]) == {"centurion"}
assert state["containers"]["centurion"] == {
    "id": f"centurion-centuriond-{state['containers']['centurion']['generation']}",
    "generation": state["containers"]["centurion"]["generation"],
    "image": sys.argv[3],
    "revision": sys.argv[2],
    "running": True,
}
assert state["containers"]["centurion"]["generation"] > 0
PY
}

assert_restored_up_preserved_container() {
  before_state=$1 before_log=$2 after_state=$3 after_log=$4
  python3 - "$before_state" "$before_log" "$after_state" "$after_log" <<'PY'
import json
import pathlib
import sys

before_state = json.loads(pathlib.Path(sys.argv[1]).read_text(encoding="utf-8"))
after_state = json.loads(pathlib.Path(sys.argv[3]).read_text(encoding="utf-8"))
before_container = before_state["containers"]["centurion"]
after_container = after_state["containers"]["centurion"]
assert before_container == after_container, (
    f"restored up changed canonical container identity/state: "
    f"{before_container!r} -> {after_container!r}")
assert before_container["id"] == f"centurion-centuriond-{before_container['generation']}"
assert before_container["generation"] > 0
assert before_state == after_state, "restored up changed engine state"

before_log = pathlib.Path(sys.argv[2]).read_text(encoding="utf-8").splitlines()
after_log = pathlib.Path(sys.argv[4]).read_text(encoding="utf-8").splitlines()
assert after_log[:len(before_log)] == before_log, "restored up rewrote the engine log"
delta = after_log[len(before_log):]
assert delta, "restored up produced no observable engine operations"

def allowed(line):
    if line == "compose version":
        return True
    if line.startswith("image inspect --format {{.Id}} "):
        return True
    if line.startswith("inspect --format "):
        return True
    if not line.startswith("compose --compatibility=false --project-name centurion "):
        return False
    return (line.endswith(" ps --all --quiet centuriond")
            or line.endswith(" start")
            or line.endswith(" ps --all"))

assert all(allowed(line) for line in delta), f"restored up used mutating/unexpected operations: {delta!r}"
assert sum(line.endswith(" start") for line in delta) == 1, delta
assert sum(line.endswith(" ps --all") for line in delta) == 1, delta
assert not any("centurion-verify-" in line for line in delta), delta
assert not any(" force-recreate" in line or line.endswith(" create")
               or " down" in line or " remove" in line for line in delta), delta
PY
}

assert_retained_install() {
  python3 - "$install_root" "$revision_one" "$revision_two" <<'PY'
import hashlib
import json
import os
import pathlib
import stat
import sys

root = pathlib.Path(sys.argv[1])
revisions = sys.argv[2:]
assert os.readlink(root / "current") == f"releases/{revisions[1]}"
for revision in revisions:
    release = root / "releases" / revision
    assert release.is_dir() and not release.is_symlink()
    digest_path = release / "release-digests.json"
    digest_document = json.loads(digest_path.read_text(encoding="utf-8"))
    for relative in (
            "bin/centurion", "bin/centurion-stack", "compose.yaml", "compose.remote-tls.yaml",
            "release.env", "release.json"):
        asset = release / relative
        assert asset.is_file() and not asset.is_symlink()
        assert hashlib.sha256(asset.read_bytes()).hexdigest() == digest_document["assets"][relative]
    assert digest_path.is_file() and not digest_path.is_symlink()
PY
}

snapshot_install_tree() {
  snapshot_root=${1:-$install_root}
  python3 - "$snapshot_root" <<'PY'
import hashlib
import json
import os
import pathlib
import stat
import sys

root = pathlib.Path(sys.argv[1])
snapshot = {}
for path in (root, *sorted(root.rglob("*"))):
    info = path.lstat()
    relative = "." if path == root else path.relative_to(root).as_posix()
    entry = {
        "mode": stat.S_IMODE(info.st_mode),
        "uid": info.st_uid,
        "gid": info.st_gid,
        "links": info.st_nlink,
    }
    if stat.S_ISDIR(info.st_mode):
        entry["type"] = "directory"
    elif stat.S_ISREG(info.st_mode):
        entry.update(type="file",
                     sha256=hashlib.sha256(path.read_bytes()).hexdigest())
    elif stat.S_ISLNK(info.st_mode):
        entry.update(type="symlink", target=os.readlink(path))
    else:
        entry["type"] = "special"
    snapshot[relative] = entry
print(json.dumps(snapshot, sort_keys=True, separators=(",", ":")))
PY
}

snapshot_file() {
  python3 - "$1" <<'PY'
import hashlib
import json
import pathlib
import stat
import sys

path = pathlib.Path(sys.argv[1])
info = path.lstat()
assert stat.S_ISREG(info.st_mode)
print(json.dumps({
    "mode": stat.S_IMODE(info.st_mode),
    "uid": info.st_uid,
    "gid": info.st_gid,
    "links": info.st_nlink,
    "size": info.st_size,
    "mtime_ns": info.st_mtime_ns,
    "sha256": hashlib.sha256(path.read_bytes()).hexdigest(),
}, sort_keys=True, separators=(",", ":")))
PY
}

install_revision "$revision_one" "$image_one" >/dev/null
test "$(readlink "$install_root/current")" = "releases/$revision_one"
rm -rf "$fixture"
test ! -e "$fixture"
run_installed up
login_url=$(run_installed auth codex)
printf '%s\n' "$login_url" | grep -F 'http://localhost:1455/auth/callback' >/dev/null
printf 'operator integration config\n' >"$install_root/cli-proxy-api/config.yaml"
chmod 0600 "$install_root/cli-proxy-api/config.yaml"
assert_state 'operator integration config'
run_installed down
assert_state 'operator integration config'
run_installed up
run_installed restart
assert_state 'operator integration config'
echo "OK: installed launcher runs after its source fixture is removed and provider lifecycle creates persistent state"

install_revision "$revision_one" "$image_one" >/dev/null
rm -rf "$fixture"
test "$(readlink "$install_root/current")" = "releases/$revision_one"
run_installed status >/dev/null
assert_state 'operator integration config'
echo "OK: same-revision real-installer reuse preserves auth, config, logs, and database state"

install_revision "$revision_two" "$image_two" >/dev/null
rm -rf "$fixture"
test "$(readlink "$install_root/current")" = "releases/$revision_two"
test -d "$install_root/releases/$revision_one"
test -d "$install_root/releases/$revision_two"
run_installed up
assert_state 'operator integration config'
grep -F "centuriond:local-$revision_two" "$engine_log" >/dev/null
assert_revision_two_container
echo "OK: upgrade changes current release and refreshes the local image tag without replacing persistent state"

python3 - "$engine_state" "$revision_one" <<'PY'
import json, pathlib, sys
path = pathlib.Path(sys.argv[1]); state = json.loads(path.read_text())
state["images"].pop(f"centuriond:local-{sys.argv[2]}", None)
for tag, image in list(state["images"].items()):
    if image == "sha256:" + "a" * 64: state["images"].pop(tag)
path.write_text(json.dumps(state, sort_keys=True) + "\n")
PY
assert_revision_two_container
cp "$engine_state" "$tmp/pre-rollback-engine.json"
cp "$engine_log" "$tmp/pre-rollback-engine.log"
ln -s "releases/$revision_one" "$install_root/.rollback-current"
CENTURION_FROM=$install_root/.rollback-current CENTURION_TO=$install_root/current \
  python3 - <<'PY'
import os
os.replace(os.environ["CENTURION_FROM"], os.environ["CENTURION_TO"])
PY
if run_installed up >"$tmp/rollback-failure.out" 2>&1; then
  fail "rollback with a missing recorded image unexpectedly started"
fi
grep -F "the selected daemon image $image_one is missing" "$tmp/rollback-failure.out" >/dev/null
test "$(readlink "$install_root/current")" = "releases/$revision_one"
cmp "$tmp/pre-rollback-engine.json" "$engine_state" >/dev/null ||
  fail "failed rollback changed canonical container or engine state"
python3 - "$tmp/pre-rollback-engine.log" "$engine_log" "$image_one" <<'PY'
import pathlib
import sys

before = pathlib.Path(sys.argv[1]).read_text(encoding="utf-8").splitlines()
after = pathlib.Path(sys.argv[2]).read_text(encoding="utf-8").splitlines()
assert after[:len(before)] == before, "rollback rewrote the existing engine log"
delta = after[len(before):]
expected = ["compose version", f"image inspect --format {{{{.Id}}}} {sys.argv[3]}"]
assert delta == expected, f"rollback engine operations were {delta!r}, expected {expected!r}"
PY
ln -s "releases/$revision_two" "$install_root/.restore-current"
CENTURION_FROM=$install_root/.restore-current CENTURION_TO=$install_root/current \
  python3 - <<'PY'
import os
os.replace(os.environ["CENTURION_FROM"], os.environ["CENTURION_TO"])
PY
cp "$engine_state" "$tmp/pre-restored-up-engine.json"
cp "$engine_log" "$tmp/pre-restored-up-engine.log"
run_installed up >/dev/null
run_installed status | grep -F running >/dev/null
assert_restored_up_preserved_container \
  "$tmp/pre-restored-up-engine.json" "$tmp/pre-restored-up-engine.log" \
  "$engine_state" "$engine_log"
assert_revision_two_container
assert_state 'operator integration config'

# Mutation-sensitivity regression: exercise a complete copy of the installed
# tree and engine fixture.  The forced recreation must trip the preservation
# oracle without giving the probe any path through which it can mutate the
# canonical synthetic installation or its engine records.
sensitivity_home=$tmp/sensitivity-home
sensitivity_install_root=$tmp/sensitivity-install
sensitivity_engine_state=$tmp/sensitivity-engine.json
sensitivity_engine_log=$tmp/sensitivity-engine.log
snapshot_install_tree >"$tmp/pre-sensitivity-install.json"
snapshot_file "$engine_state" >"$tmp/pre-sensitivity-engine-metadata.json"
snapshot_file "$engine_log" >"$tmp/pre-sensitivity-log-metadata.json"
cp -p "$engine_state" "$tmp/pre-sensitivity-engine.json"
cp -p "$engine_log" "$tmp/pre-sensitivity-engine.log"
cp -Rp "$install_root" "$sensitivity_install_root"
snapshot_install_tree "$sensitivity_install_root" >"$tmp/sensitivity-install-copy.json"
cmp "$tmp/pre-sensitivity-install.json" "$tmp/sensitivity-install-copy.json" >/dev/null ||
  fail "mutation-probe install copy did not preserve tree content and metadata"
mkdir -p "$sensitivity_home"
chmod 0700 "$sensitivity_home"
cp -p "$engine_state" "$sensitivity_engine_state"
cp -p "$engine_log" "$sensitivity_engine_log"
python3 - "$sensitivity_install_root" "$revision_two" <<'PY'
import os
import pathlib
import sys

root = pathlib.Path(sys.argv[1])
expected_release = root / "releases" / sys.argv[2]
assert os.readlink(root / "current") == f"releases/{sys.argv[2]}"
assert (root / "current").resolve() == expected_release.resolve()
assert (root / "current" / "bin" / "centurion-stack").resolve().is_file()
assert root.resolve() in (root / "current" / "bin" / "centurion-stack").resolve().parents
PY
(
  TEST_RUN_HOME=$sensitivity_home \
    TEST_RUN_INSTALL_ROOT=$sensitivity_install_root \
    TEST_RUN_ENGINE_STATE=$sensitivity_engine_state \
    TEST_RUN_ENGINE_LOG=$sensitivity_engine_log \
    TEST_FORCE_CANONICAL_RECREATE_ON_START=1 run_installed up >/dev/null
)
if assert_restored_up_preserved_container \
    "$tmp/pre-sensitivity-engine.json" "$tmp/pre-sensitivity-engine.log" \
    "$sensitivity_engine_state" "$sensitivity_engine_log" >/dev/null 2>&1; then
  fail "restored-up preservation oracle missed a forced canonical recreation"
fi
snapshot_install_tree >"$tmp/post-sensitivity-install.json"
cmp "$tmp/pre-sensitivity-install.json" "$tmp/post-sensitivity-install.json" >/dev/null ||
  fail "isolated mutation probe changed the canonical installed tree"
cmp "$tmp/pre-sensitivity-engine.json" "$engine_state" >/dev/null ||
  fail "isolated mutation probe changed canonical engine state"
cmp "$tmp/pre-sensitivity-engine.log" "$engine_log" >/dev/null ||
  fail "isolated mutation probe changed the canonical engine log"
snapshot_file "$engine_state" >"$tmp/post-sensitivity-engine-metadata.json"
snapshot_file "$engine_log" >"$tmp/post-sensitivity-log-metadata.json"
cmp "$tmp/pre-sensitivity-engine-metadata.json" \
  "$tmp/post-sensitivity-engine-metadata.json" >/dev/null ||
  fail "isolated mutation probe changed canonical engine-state metadata"
cmp "$tmp/pre-sensitivity-log-metadata.json" \
  "$tmp/post-sensitivity-log-metadata.json" >/dev/null ||
  fail "isolated mutation probe changed canonical engine-log metadata"
case $sensitivity_install_root in
  "$tmp"/*) chmod -R u+rwX "$sensitivity_install_root" "$sensitivity_home" 2>/dev/null || :
    rm -rf "$sensitivity_install_root" "$sensitivity_home" ;;
  *) fail "refused to clean mutation-probe copy outside the temporary root" ;;
esac
rm -f "$sensitivity_engine_state" "$sensitivity_engine_log"
echo "OK: unavailable rollback leaves the running revision-two container unchanged; restored up is nonmutating and its oracle rejects forced recreation"

cp "$engine_state" "$tmp/pre-refused-purge-engine.json"
cp "$install_root/cli-proxy-api/config.yaml" "$tmp/pre-refused-purge-config.yaml"
snapshot_install_tree >"$tmp/pre-refused-purge-install.json"
pre_refused_purge_current=$(readlink "$install_root/current")
if run_installed purge-state --confirm wrong >"$tmp/purge-refused.out" 2>&1; then
  fail "incorrect destructive confirmation unexpectedly succeeded"
fi
cmp "$tmp/pre-refused-purge-engine.json" "$engine_state" >/dev/null ||
  fail "incorrect destructive confirmation changed engine state"
cmp "$tmp/pre-refused-purge-config.yaml" "$install_root/cli-proxy-api/config.yaml" >/dev/null ||
  fail "incorrect destructive confirmation changed operator configuration"
snapshot_install_tree >"$tmp/post-refused-purge-install.json"
cmp "$tmp/pre-refused-purge-install.json" "$tmp/post-refused-purge-install.json" >/dev/null ||
  fail "incorrect destructive confirmation changed the installed or persistent-state tree"
test "$(readlink "$install_root/current")" = "$pre_refused_purge_current" ||
  fail "incorrect destructive confirmation changed the selected release"
assert_retained_install
assert_state 'operator integration config'
run_installed purge-state --confirm 'DELETE CENTURION AUTH LOGS AND DATABASE' >/dev/null
assert_retained_install
python3 - "$install_root" "$engine_state" <<'PY'
import json
import os
import pathlib
import stat
import sys

root = pathlib.Path(sys.argv[1])
state = json.loads(pathlib.Path(sys.argv[2]).read_text(encoding="utf-8"))
config = root / "cli-proxy-api" / "config.yaml"
assert config.read_text(encoding="utf-8") == "operator integration config\n"
config_info = config.stat()
assert config_info.st_uid == os.getuid()
assert stat.S_IMODE(config_info.st_mode) == 0o600
for name in ("auth", "logs"):
    directory = root / "cli-proxy-api" / name
    info = directory.stat()
    assert directory.is_dir() and not directory.is_symlink()
    assert info.st_uid == os.getuid()
    assert stat.S_IMODE(info.st_mode) == 0o700
    assert list(directory.iterdir()) == []
assert state["volume"] is False
assert "centurion" not in state["containers"]
PY
run_installed status | grep -F stopped >/dev/null
python3 - "$install_root" "$engine_state" <<'PY'
import json, pathlib, sys
root = pathlib.Path(sys.argv[1])
state = json.loads(pathlib.Path(sys.argv[2]).read_text(encoding="utf-8"))
assert state["volume"] is False
assert "centurion" not in state["containers"]
assert list((root / "cli-proxy-api" / "auth").iterdir()) == []
assert list((root / "cli-proxy-api" / "logs").iterdir()) == []
PY

test ! -e "$fixture"
test "$install_root" != "$HOME/.centurion"
case $(cat "$engine_log") in *"$HOME/.centurion"*) fail "fake engine saw the real canonical install root" ;; esac
echo "OK: wrong confirmation changes nothing; exact purge leaves empty protected state roots, config, both releases, and the launcher usable"
echo "All installed stack integration checks passed"
