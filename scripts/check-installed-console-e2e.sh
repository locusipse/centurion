#!/bin/sh

# Cross the complete installed boundary: a synthetic committed checkout is
# published by the real installer, the installed launcher creates a uniquely
# named Compose project, and both clients talk to the recorded daemon image
# through that Compose topology. The model service is an isolated,
# CLIProxyAPI-compatible container built from the deterministic test server;
# no live provider credentials are required or inspected.
set -eu

repo_root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
build_dir=${CENTURION_E2E_BUILD_DIR:-$repo_root/build/debug}
source_cli=$build_dir/bin/centurion
docker_config=${DOCKER_CONFIG:-$HOME/.docker}
tmp_unresolved=$(mktemp -d "${TMPDIR:-/tmp}/centurion-installed-console.XXXXXX")
tmp=$(CDPATH= cd -- "$tmp_unresolved" && pwd -P)
home=$tmp/home
install_root=$tmp/install-root
fixture=$tmp/checkout
shim_bin=$tmp/bin
provider_context=$tmp/provider
nonce=$(basename "$tmp" | tr '[:upper:]' '[:lower:]' | tr -cd 'a-z0-9')
project=centurion-e2e-$nonce
provider_image=centurion-cliproxyapi-e2e:$nonce
stack_up=0
provider_built=0
daemon_tag=
keep_failed_state=${CENTURION_E2E_KEEP_FAILED_STATE:-0}

fail() { echo "installed console e2e error: $*" >&2; exit 1; }

stack() {
  HOME=$home DOCKER_CONFIG=$docker_config CENTURION_INSTALL_ROOT=$install_root \
    CENTURION_TEST_COMPOSE_PROJECT=$project \
    CENTURION_PORT=$daemon_port CLIPROXYAPI_PORT=$provider_port \
    CLIPROXYAPI_IMAGE=$provider_image \
    "$install_root/bin/centurion-stack" "$@"
}

cleanup() {
  status=$?
  if [ "$status" -ne 0 ] && [ "$keep_failed_state" = 1 ]; then
    echo "installed console e2e preserved failure state at $tmp (project $project)" >&2
    return "$status"
  fi
  if [ "$stack_up" = 1 ] && [ -x "$install_root/bin/centurion-stack" ]; then
    stack down >/dev/null 2>&1 || :
  fi
  docker volume rm "${project}_centuriond-db" >/dev/null 2>&1 || :
  if [ "$provider_built" = 1 ]; then
    docker image rm "$provider_image" >/dev/null 2>&1 || :
  fi
  if [ -n "$daemon_tag" ]; then
    docker image rm "$daemon_tag" >/dev/null 2>&1 || :
  fi
  if [ "$status" -ne 0 ]; then
    for diagnostic in "$tmp/install.log" "$tmp/stack-up.log" "$tmp/repl.log" \
      "$tmp/tui.log" "$tmp/restart-repl.log" "$tmp/final-repl.log"; do
      if [ -f "$diagnostic" ]; then
        echo "--- $(basename "$diagnostic") ---" >&2
        tail -n 160 "$diagnostic" >&2 || :
      fi
    done
    docker ps --all --filter "label=com.docker.compose.project=$project" >&2 || :
  fi
  chmod -R u+rwX "$tmp" 2>/dev/null || :
  rm -rf "$tmp"
  return "$status"
}
trap cleanup EXIT HUP INT TERM

test -x "$source_cli" || fail "build the selected preset before this gate: missing $source_cli"
docker compose version >/dev/null 2>&1 || fail "Docker Compose v2 is required"
mkdir -m 0700 "$home" "$fixture" "$shim_bin" "$provider_context"

# Record only canonical resource identities, never authentication contents.
# The synthetic scenario must leave both filesystem and Docker ownership
# surfaces byte-for-byte/address-for-address unchanged.
canonical_auth=$HOME/.centurion/cli-proxy-api/auth
canonical_auth_identity=$(python3 - "$canonical_auth" <<'PY'
import os
import pathlib
import sys
path = pathlib.Path(sys.argv[1])
try:
    info = path.lstat()
except FileNotFoundError:
    print("missing")
else:
    print(f"{info.st_dev}:{info.st_ino}:{info.st_mode}:{info.st_uid}:{info.st_gid}")
PY
)
canonical_containers=$(docker ps --all --quiet --filter label=com.docker.compose.project=centurion | sort)

# Copy the current tracked/unignored source into an isolated Git repository so
# install.sh observes real committed input even while the orchestrator owns an
# intentionally uncommitted barrel in the operator checkout.
python3 - "$repo_root" "$fixture" <<'PY'
import pathlib
import shutil
import subprocess
import sys
source = pathlib.Path(sys.argv[1])
target = pathlib.Path(sys.argv[2])
listed = subprocess.check_output(
    ["git", "-C", str(source), "ls-files", "--cached", "--others", "--exclude-standard", "-z"]
)
for raw in listed.split(b"\0"):
    if not raw:
        continue
    relative = pathlib.Path(raw.decode())
    destination = target / relative
    destination.parent.mkdir(parents=True, exist_ok=True)
    shutil.copy2(source / relative, destination)
PY
# Harness-only edits must not invalidate the expensive daemon compile layer.
# The installer still commits and executes this script from the fixture; only
# Docker's daemon-image context omits it.
printf '\nscripts/check-installed-console-e2e.sh\n' >>"$fixture/.dockerignore"
git -C "$fixture" init --quiet
git -C "$fixture" config user.name centurion-e2e
git -C "$fixture" config user.email centurion-e2e.invalid
git -C "$fixture" add --all
git -C "$fixture" commit --quiet -m 'synthetic installed console fixture'
revision=$(git -C "$fixture" rev-parse HEAD)
daemon_tag=centuriond:local-$revision

# The installer itself remains real. On macOS this narrow CMake shim reuses the
# already-gated host CLI rather than compiling a second multi-gigabyte tree;
# Docker still performs the real daemon runtime build and records its immutable
# image ID.
cat >"$shim_bin/cmake" <<'SH'
#!/bin/sh
set -eu
case " $* " in
  *" --build "*)
    mkdir -p build/release/bin
    cp "${CENTURION_E2E_SOURCE_CLI:?}" build/release/bin/centurion
    chmod 0755 build/release/bin/centurion
    ;;
esac
SH
chmod 0755 "$shim_bin/cmake"
HOME=$home DOCKER_CONFIG=$docker_config CENTURION_INSTALL_ROOT=$install_root CENTURION_E2E_SOURCE_CLI=$source_cli \
  PATH="$shim_bin:$PATH" "$fixture/scripts/install.sh" >"$tmp/install.log" 2>&1

release=$install_root/releases/$revision
test "$(readlink "$install_root/current")" = "releases/$revision"
test -x "$install_root/bin/centurion"
test -x "$install_root/bin/centurion-stack"
recorded_image=$(python3 - "$release/release.json" <<'PY'
import json
import pathlib
import sys
print(json.loads(pathlib.Path(sys.argv[1]).read_text())["daemon_image_id"])
PY
)
test "$(docker image inspect --format '{{.Id}}' "$recorded_image")" = "$recorded_image"

# Allocate noncanonical loopback publications for the daemon and provider.
set -- $(python3 - <<'PY'
import socket
sockets = []
for _ in range(2):
    listener = socket.socket()
    listener.bind(("127.0.0.1", 0))
    sockets.append(listener)
print(*(listener.getsockname()[1] for listener in sockets))
PY
)
daemon_port=$1
provider_port=$2
case $daemon_port:$provider_port in
  *:1455|1455:*|*:8317|8317:*|*:18317|18317:*|*:47932|47932:*|*:51121|51121:*|*:54545|54545:*)
    fail "ephemeral allocation selected a reserved Centurion/provider port"
    ;;
esac
test "$daemon_port" != "$provider_port"
printf '{"port":%s}\n' "$daemon_port" >"$install_root/config"
chmod 0600 "$install_root/config"
printf '{"fixture":"preserved-auth"}\n' >"$install_root/cli-proxy-api/auth/provider.json"
printf 'provider log sentinel\n' >"$install_root/cli-proxy-api/logs/provider.log"
chmod 0600 "$install_root/cli-proxy-api/auth/provider.json" \
  "$install_root/cli-proxy-api/logs/provider.log"
auth_before=$(shasum -a 256 "$install_root/cli-proxy-api/auth/provider.json")
log_before=$(shasum -a 256 "$install_root/cli-proxy-api/logs/provider.log")

cp "$fixture/tests/fakes/cliproxyapi.py" "$provider_context/cliproxyapi.py"
cat >"$provider_context/scenario.json" <<'JSON'
{
  "required_api_key": "centurion-dev",
  "models": [
    {"id":"gpt-5.4-mini","object":"model","owned_by":"openai"}
  ],
  "responses": [
    {
      "request":{"method":"POST","path":"/v1/chat/completions"},
      "response":{"status":200,"headers":{"Content-Type":"text/event-stream"},"stream":[
        {"id":"installed-chat-request","model":"gpt-5.4-mini","choices":[{"index":0,"delta":{"content":"installed chat answer"},"finish_reason":"stop"}],"usage":{"prompt_tokens":4,"completion_tokens":3,"total_tokens":7}},
        "[DONE]"
      ]}
    },
    {
      "request":{"method":"POST","path":"/v1/chat/completions"},
      "response":{"status":200,"headers":{"Content-Type":"text/event-stream"},"stream":[
        {"id":"installed-tool-request","model":"gpt-5.4-mini","choices":[{"index":0,"delta":{"tool_calls":[{"index":0,"id":"call_forbidden","type":"function","function":{"name":"shell","arguments":"{}"}}]},"finish_reason":"tool_calls"}],"usage":{"prompt_tokens":4,"completion_tokens":3,"total_tokens":7}},
        "[DONE]"
      ]}
    },
    {
      "request":{"method":"POST","path":"/v1/chat/completions"},
      "response":{"status":200,"headers":{"Content-Type":"text/event-stream"},"stream":[
        {"id":"installed-post-restart-request","model":"gpt-5.4-mini","choices":[{"index":0,"delta":{"content":"installed post-restart answer"},"finish_reason":"stop"}],"usage":{"prompt_tokens":4,"completion_tokens":3,"total_tokens":7}},
        "[DONE]"
      ]}
    }
  ]
}
JSON
cat >"$provider_context/Dockerfile" <<'DOCKERFILE'
FROM python:3.11-slim
WORKDIR /app
COPY cliproxyapi.py scenario.json ./
CMD ["python3", "/app/cliproxyapi.py", "--scenario", "/app/scenario.json", "--host", "0.0.0.0", "--port", "8317", "--allow-non-loopback"]
DOCKERFILE
docker build --pull=false --tag "$provider_image" "$provider_context" >/dev/null
provider_built=1

# This is an isolated compatible provider because a live shared provider would
# make the gate depend on operator credentials and mutate their request/auth
# lifecycle. The real installed Compose service/network boundary is retained.
if ! stack up >"$tmp/stack-up.log" 2>&1; then
  fail "installed launcher could not start the synthetic Compose project"
fi
stack_up=1
python3 - "$daemon_port" <<'PY'
import socket
import sys
import time
port = int(sys.argv[1])
for _ in range(400):
    try:
        with socket.create_connection(("127.0.0.1", port), timeout=0.1):
            raise SystemExit(0)
    except OSError:
        time.sleep(0.05)
raise SystemExit("installed Compose daemon did not become reachable")
PY

daemon_container=$(docker ps --all --quiet \
  --filter "label=com.docker.compose.project=$project" \
  --filter label=com.docker.compose.service=centuriond)
provider_container=$(docker ps --all --quiet \
  --filter "label=com.docker.compose.project=$project" \
  --filter label=com.docker.compose.service=centurion-cli-proxy-api)
test -n "$daemon_container" && test -n "$provider_container"
test "$(docker inspect --format '{{.Image}}' "$daemon_container")" = "$recorded_image"
test "$(docker inspect --format '{{range .NetworkSettings.Networks}}{{.NetworkID}}{{end}}' "$daemon_container")" = \
  "$(docker inspect --format '{{range .NetworkSettings.Networks}}{{.NetworkID}}{{end}}' "$provider_container")"

# Compose starts dependencies in order but deliberately does not claim a
# readiness contract for CLIProxyAPI. Wait for the compatible provider through
# its published service boundary, then restart only the recorded daemon image
# so its one-shot capability discovery observes a ready provider.
python3 - "$provider_port" <<'PY'
import json, sys, time, urllib.request
url = f"http://127.0.0.1:{int(sys.argv[1])}/__fake/health"
for _ in range(200):
    try:
        with urllib.request.urlopen(url, timeout=0.1) as response:
            if json.load(response).get("status") == "ready": raise SystemExit(0)
    except Exception:
        time.sleep(0.05)
raise SystemExit("isolated compatible provider did not become ready")
PY
docker restart "$daemon_container" >/dev/null
python3 - "$daemon_container" <<'PY'
import json, subprocess, sys, time
container = sys.argv[1]
for _ in range(300):
    state = json.loads(subprocess.check_output(["docker", "inspect", container]))[0]["State"]
    if state.get("Health", {}).get("Status") == "healthy": raise SystemExit(0)
    if not state.get("Running", False): raise SystemExit("installed daemon exited during restart")
    time.sleep(0.05)
raise SystemExit("installed daemon did not become healthy after provider readiness")
PY

python3 - "$install_root/bin/centurion" "$install_root" "$tmp/preflight-repl.log" <<'PY'
import os, pathlib, pty, select, sys, time
cli, config, log_path = sys.argv[1:]
pid, descriptor = pty.fork()
if pid == 0:
    os.execv(cli, ["centurion", "repl", "--config-dir", config])
output = bytearray(); deadline = time.monotonic() + 45
help_sent = refresh_sent = quit_sent = False
try:
    while time.monotonic() < deadline:
        readable, _, _ = select.select([descriptor], [], [], 0.1)
        if readable:
            try: chunk = os.read(descriptor, 65536)
            except OSError: break
            if not chunk: break
            output.extend(chunk)
        if b"connected session" in output and b"centurion> " in output and not help_sent:
            os.write(descriptor, b"/help\r"); help_sent = True
        catalog_ready = (b"/models refresh" in output and
                         b"/interaction answer <interaction-id> <answer>" in output and
                         b"/quit, /exit, :quit" in output)
        if catalog_ready and not refresh_sent:
            os.write(descriptor, b"/models refresh\r"); refresh_sent = True
        if refresh_sent and b"refresh.qualified_count: 1" in output and not quit_sent:
            os.write(descriptor, b"/quit\r"); quit_sent = True
        if quit_sent:
            ended, status = os.waitpid(pid, os.WNOHANG)
            if ended:
                if os.waitstatus_to_exitcode(status) != 0:
                    raise SystemExit("installed catalog/model-refresh preflight failed")
                break
    else:
        raise SystemExit("installed catalog/model-refresh preflight timed out")
finally:
    pathlib.Path(log_path).write_bytes(output)
    try: os.close(descriptor)
    except OSError: pass
if not (help_sent and refresh_sent and quit_sent):
    raise SystemExit("installed catalog/model-refresh preflight was incomplete")
PY

session_file=$tmp/session-id
python3 - "$install_root/bin/centurion" "$install_root" "$session_file" "$tmp/repl.log" <<'PY'
import os, pathlib, pty, re, select, signal, sys, time
cli, config, session_path, log_path = sys.argv[1:]
pid, descriptor = pty.fork()
if pid == 0:
    os.execv(cli, ["centurion", "repl", "--config-dir", config])
output = bytearray(); deadline = time.monotonic() + 45
workflow_sent = chat_sent = False
try:
    while time.monotonic() < deadline:
        readable, _, _ = select.select([descriptor], [], [], 0.1)
        if readable:
            try: chunk = os.read(descriptor, 65536)
            except OSError: break
            if not chunk: break
            output.extend(chunk)
        match = re.search(rb"connected session ([0-9a-f-]{36})", output)
        if match and b"centurion> " in output and not chat_sent:
            os.write(descriptor, b"hello from installed artifacts\r"); chat_sent = True
        if b"installed chat answer" in output and not workflow_sent:
            os.write(descriptor, b"/workflow run 00000000-0000-7000-8000-0000000000f1\r"); workflow_sent = True
        if workflow_sent and b"] ok: run " in output:
            pathlib.Path(session_path).write_bytes(match.group(1) + b"\n")
            os.kill(pid, signal.SIGKILL); os.waitpid(pid, 0); break
    else: raise SystemExit("installed REPL scenario timed out")
finally:
    pathlib.Path(log_path).write_bytes(output)
    try: os.close(descriptor)
    except OSError: pass
if not pathlib.Path(session_path).is_file():
    raise SystemExit("installed REPL did not admit the workflow command")
PY
session_id=$(cat "$session_file")

python3 - "$install_root/bin/centurion" "$install_root" "$session_id" "$tmp/tui.log" <<'PY'
import fcntl, os, pathlib, pty, select, signal, struct, sys, termios, time
cli, config, session_id, log_path = sys.argv[1:]
pid, descriptor = pty.fork()
if pid == 0: os.execv(cli, ["centurion", "tui", "--config-dir", config, "--session", session_id])
fcntl.ioctl(descriptor, termios.TIOCSWINSZ, struct.pack("HHHH", 30, 100, 0, 0))
output = bytearray(); deadline = time.monotonic() + 30
detached = completed = reaped = stream_closed = False
try:
    while time.monotonic() < deadline:
        readable, _, _ = select.select([] if stream_closed else [descriptor], [], [], 0.1)
        if readable and not stream_closed:
            try: chunk = os.read(descriptor, 65536)
            except OSError:
                chunk = b""; stream_closed = True
            if chunk: output.extend(chunk)
            else: stream_closed = True
        if b"installed chat answer" in output and b"/workflow run" in output and not detached:
            # Ctrl-Q is the shipped/documented dedicated TUI detach control.
            os.write(descriptor, b"\x11"); detached = True
        ended, status = os.waitpid(pid, os.WNOHANG)
        if ended:
            reaped = True
            if os.waitstatus_to_exitcode(status) != 0:
                raise SystemExit("installed TUI failed")
            if not detached:
                raise SystemExit("installed TUI exited before the handoff was requested")
            completed = True
            break
    if not completed:
        raise SystemExit("installed TUI handoff timed out or terminated before clean detach")
finally:
    pathlib.Path(log_path).write_bytes(output)
    try: os.close(descriptor)
    except OSError: pass
    if not reaped:
        try: os.kill(pid, signal.SIGKILL)
        except ProcessLookupError: pass
        try: os.waitpid(pid, 0)
        except ChildProcessError: pass
if b"\x1b[?1049l" not in output or b"\x1b[?25h" not in output:
    raise SystemExit("installed TUI did not restore screen and cursor state")
PY

docker restart "$daemon_container" >/dev/null
python3 - "$daemon_port" <<'PY'
import socket, sys, time
for _ in range(400):
    try:
        with socket.create_connection(("127.0.0.1", int(sys.argv[1])), timeout=0.1): raise SystemExit(0)
    except OSError: time.sleep(0.05)
raise SystemExit("restarted installed daemon did not become reachable")
PY
python3 - "$install_root/bin/centurion" "$install_root" "$session_id" "$tmp/restart-repl.log" <<'PY'
import os, pathlib, pty, select, sys, time
cli, config, session_id, log_path = sys.argv[1:]
pid, descriptor = pty.fork()
if pid == 0: os.execv(cli, ["centurion", "repl", "--config-dir", config, "--session", session_id])
output = bytearray(); deadline = time.monotonic() + 45
tool_sent = False
while time.monotonic() < deadline:
    readable, _, _ = select.select([descriptor], [], [], 0.1)
    if readable:
        try: chunk = os.read(descriptor, 65536)
        except OSError: break
        if not chunk: break
        output.extend(chunk)
    if b"connected session" in output and b"centurion> " in output and not tool_sent:
        os.write(descriptor, b"attempt a forbidden tool\r"); tool_sent = True
    if tool_sent and b"CONSOLE_TURN_STATUS_FAILED" in output:
        os.kill(pid, 9); os.waitpid(pid, 0); break
else: raise SystemExit("restart REPL did not reject the unexpected tool request")
pathlib.Path(log_path).write_bytes(output); os.close(descriptor)
PY

python3 - "$install_root/bin/centurion" "$install_root" "$session_id" "$tmp/final-repl.log" <<'PY'
import os, pathlib, pty, select, sys, time
cli, config, session_id, log_path = sys.argv[1:]
pid, descriptor = pty.fork()
if pid == 0: os.execv(cli, ["centurion", "repl", "--config-dir", config, "--session", session_id])
output = bytearray(); deadline = time.monotonic() + 45
chat_sent = quit_sent = False
while time.monotonic() < deadline:
    readable, _, _ = select.select([descriptor], [], [], 0.1)
    if readable:
        try: chunk = os.read(descriptor, 65536)
        except OSError: break
        if not chunk: break
        output.extend(chunk)
    if b"CONSOLE_TURN_STATUS_FAILED" in output and not chat_sent:
        os.write(descriptor, b"chat after daemon restart\r"); chat_sent = True
    if b"installed post-restart answer" in output and not quit_sent:
        os.write(descriptor, b":quit\r"); quit_sent = True
    if quit_sent:
        ended, status = os.waitpid(pid, os.WNOHANG)
        if ended:
            if os.waitstatus_to_exitcode(status) != 0: raise SystemExit("final REPL failed")
            break
else: raise SystemExit("post-restart installed chat timed out")
pathlib.Path(log_path).write_bytes(output); os.close(descriptor)
PY

python3 - "$provider_port" "$tmp/provider-requests.json" <<'PY'
import json, pathlib, sys, urllib.request
with urllib.request.urlopen(f"http://127.0.0.1:{int(sys.argv[1])}/__fake/requests", timeout=2) as response:
    requests = json.load(response)["requests"]
pathlib.Path(sys.argv[2]).write_text(json.dumps(requests, sort_keys=True))
provider = [request for request in requests if request["path"].startswith("/v1/")]
if len([request for request in provider if request["path"] == "/v1/models"]) < 2:
    raise SystemExit("installed daemon did not rediscover models after restart")
chat = [request for request in provider if request["path"] == "/v1/chat/completions"]
if len(chat) != 3:
    raise SystemExit(f"expected three installed chat requests, observed {len(chat)}")
if any(request["headers"].get("authorization") != "<redacted>" for request in provider):
    raise SystemExit("installed discovery or chat request was not authenticated")
if any(request["json"].get("model") != "gpt-5.4-mini" or request["json"].get("tools") != [] for request in chat):
    raise SystemExit("installed chat did not freeze the qualified model and empty tool set")
PY

# Stop the daemon cleanly so its WAL is checkpointed, then inspect the database
# copied from the installed named volume without adding tools to the image.
docker stop "$daemon_container" >/dev/null
docker cp "$daemon_container:/var/lib/centuriond/centurion.db" "$tmp/installed.db" >/dev/null
python3 - "$tmp/installed.db" <<'PY'
import sqlite3, sys
database = sqlite3.connect(f"file:{sys.argv[1]}?mode=ro", uri=True)
database.row_factory = sqlite3.Row
one = lambda sql: database.execute(sql).fetchone()[0]
active = database.execute("""
SELECT generation.id, generation.snapshot_id
FROM model_route_generations AS generation
JOIN model_discovery_snapshots AS snapshot ON snapshot.id = generation.snapshot_id
WHERE generation.active = 1
  AND snapshot.status = 'succeeded'
  AND snapshot.discovered_count = 1
  AND snapshot.qualified_count = 1
  AND snapshot.unqualified_count = 0
""").fetchall()
if len(active) != 1:
    raise SystemExit("installed restart did not publish exactly one complete active generation")
generation_id, active_snapshot = active[0]
if one(f"SELECT count(*) FROM model_qualified_routes WHERE generation_id = '{generation_id}'") != 1:
    raise SystemExit("active installed generation does not contain one complete qualified route")
attempts = database.execute("""
SELECT status, failure_class, endpoint_adapter, registry_entry_version,
       registry_generation, discovery_snapshot_id, qualification_hash
FROM model_attempts ORDER BY started_at, ordinal
""").fetchall()
if len(attempts) != 3:
    raise SystemExit(f"expected three frozen installed model attempts, observed {len(attempts)}")
if any(row["endpoint_adapter"] != "openai-chat-completions-v1" or
       row["registry_entry_version"] != "1" or
       row["registry_generation"] != "centurion-interactive-chat-v1" or
       len(row["qualification_hash"] or "") != 64 for row in attempts):
    raise SystemExit("installed model attempt lost frozen qualification provenance")
if not any(row["discovery_snapshot_id"] != active_snapshot for row in attempts[:-1]):
    raise SystemExit("pre-restart attempts did not retain their historical discovery generation")
if attempts[-1]["discovery_snapshot_id"] != active_snapshot or attempts[-1]["status"] != "completed":
    raise SystemExit("post-restart turn did not use the newly committed active generation")
tool_failures = [row for row in attempts if row["failure_class"] == "unsupported_tool_call"]
if len(tool_failures) != 1 or tool_failures[0]["status"] != "failed":
    raise SystemExit("unexpected installed tool request was not rejected before response commitment")
if one("SELECT count(*) FROM console_turns WHERE status = 'failed' AND response_entry_id IS NULL") != 1:
    raise SystemExit("rejected tool turn produced a durable transcript response")
if one("SELECT count(*) FROM console_entries WHERE kind = 'assistant_output'") != 2:
    raise SystemExit("installed transcript response count does not match the two successful turns")
database.close()
PY

stack down >/dev/null
stack_up=0
test "$(shasum -a 256 "$install_root/cli-proxy-api/auth/provider.json")" = "$auth_before"
test "$(shasum -a 256 "$install_root/cli-proxy-api/logs/provider.log")" = "$log_before"
docker volume inspect "${project}_centuriond-db" >/dev/null

# Model asset-only uninstall after ordinary stack shutdown. Persistent provider
# state and the named database volume remain; only release selectors disappear.
rm -f "$install_root/bin" "$install_root/current"
rm -rf "$release"
test ! -e "$install_root/bin" && test ! -e "$install_root/current" && test ! -e "$release"
test -f "$install_root/cli-proxy-api/auth/provider.json"
docker volume inspect "${project}_centuriond-db" >/dev/null

test "$canonical_auth_identity" = "$(python3 - "$canonical_auth" <<'PY'
import pathlib, sys
path = pathlib.Path(sys.argv[1])
try: info = path.lstat()
except FileNotFoundError: print("missing")
else: print(f"{info.st_dev}:{info.st_ino}:{info.st_mode}:{info.st_uid}:{info.st_gid}")
PY
)"
test "$canonical_containers" = "$(docker ps --all --quiet --filter label=com.docker.compose.project=centurion | sort)"

echo "OK: real installer publishes REPL/TUI and records the immutable daemon image"
echo "OK: installed launcher crosses an isolated Compose daemon/provider topology on synthetic ports and project"
echo "OK: installed catalog/local controls, manual model refresh, capability-free discovery, zero-tool enforcement, and frozen route provenance succeed"
echo "OK: REPL/TUI handoff, abrupt disconnect, Compose restart, reattach, and later-generation chat succeed"
echo "OK: ordinary down and asset removal preserve synthetic provider/database state and canonical Centurion identities"
echo "All 5 installed interactive console scenarios passed"
