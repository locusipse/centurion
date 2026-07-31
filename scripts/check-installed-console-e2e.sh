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
workspace_root=$tmp/workspace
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
    CENTURION_PORT=$daemon_port CENTURION_REMOTE_TLS_PORT=$remote_tls_port \
    CLIPROXYAPI_PORT=$provider_port \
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
    for diagnostic in "$tmp/install.log" "$tmp/stack-up.log" "$tmp/preflight-repl.log" "$tmp/repl.log" \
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
command -v openssl >/dev/null 2>&1 || fail "openssl is required for the remote TLS reachability check"
mkdir -m 0700 "$home" "$fixture" "$shim_bin" "$provider_context" "$workspace_root"
printf 'installed workspace evidence\n' >"$workspace_root/note.txt"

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
import os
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
    source_path = source / relative
    destination = target / relative
    destination.parent.mkdir(parents=True, exist_ok=True)
    # Git records symlinks as links, including links to directories. Preserve
    # their target text instead of letting copy2 dereference them into the
    # isolated fixture (or fail when the target is a directory).
    if source_path.is_symlink():
        destination.symlink_to(os.readlink(source_path))
        continue
    shutil.copy2(source_path, destination)

# The repository's legacy unanchored build-* ignore pattern also matches
# Botan's upstream src/build-data directory. Preserve that required vendored
# configure input in the synthetic committed checkout used by this gate.
botan_build_data = pathlib.Path("vendor/botan/d9ea/src/build-data")
shutil.copytree(
    source / botan_build_data,
    target / botan_build_data,
    dirs_exist_ok=True,
)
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

# Allocate noncanonical loopback publications for the daemon, remote TLS, and provider.
set -- $(python3 - <<'PY'
import socket
sockets = []
for _ in range(3):
    listener = socket.socket()
    listener.bind(("127.0.0.1", 0))
    sockets.append(listener)
print(*(listener.getsockname()[1] for listener in sockets))
PY
)
daemon_port=$1
remote_tls_port=$2
provider_port=$3
case $daemon_port:$remote_tls_port:$provider_port in
  *:1455|1455:*|*:8317|8317:*|*:18317|18317:*|*:47932|47932:*|*:51121|51121:*|*:54545|54545:*)
    fail "ephemeral allocation selected a reserved Centurion/provider port"
    ;;
esac
test "$daemon_port" != "$remote_tls_port"
test "$daemon_port" != "$provider_port"
test "$remote_tls_port" != "$provider_port"
printf '{"port":%s}\n' "$daemon_port" >"$install_root/config"
chmod 0600 "$install_root/config"
printf '{"fixture":"preserved-auth"}\n' >"$install_root/cli-proxy-api/auth/provider.json"
printf 'provider log sentinel\n' >"$install_root/cli-proxy-api/logs/provider.log"
chmod 0600 "$install_root/cli-proxy-api/auth/provider.json" \
  "$install_root/cli-proxy-api/logs/provider.log"
auth_before=$(shasum -a 256 "$install_root/cli-proxy-api/auth/provider.json")
log_before=$(shasum -a 256 "$install_root/cli-proxy-api/logs/provider.log")

# The remote overlay publishes only to host loopback, but Docker DNAT reaches
# the daemon's routable container interface. An enabled installed policy must
# therefore use 0.0.0.0 in the container; the mTLS handshake below proves the
# complete host-loopback -> published port -> container listener path.
openssl req -x509 -newkey rsa:2048 -nodes -days 1 \
  -subj '/CN=centurion-installed-e2e-ca' \
  -keyout "$tmp/service-plane-ca-key.pem" \
  -out "$install_root/service-plane-trust-roots.pem" >/dev/null 2>&1
openssl req -newkey rsa:2048 -nodes \
  -subj '/CN=centurion-installed-e2e-server' \
  -keyout "$install_root/service-plane-private-key.pem" \
  -out "$tmp/service-plane-server.csr" >/dev/null 2>&1
openssl x509 -req -days 1 -in "$tmp/service-plane-server.csr" \
  -CA "$install_root/service-plane-trust-roots.pem" \
  -CAkey "$tmp/service-plane-ca-key.pem" -CAcreateserial \
  -out "$install_root/service-plane-certificate.pem" >/dev/null 2>&1
openssl req -newkey rsa:2048 -nodes \
  -subj '/CN=centurion-installed-e2e-client' \
  -keyout "$tmp/service-plane-client-key.pem" \
  -out "$tmp/service-plane-client.csr" >/dev/null 2>&1
openssl x509 -req -days 1 -in "$tmp/service-plane-client.csr" \
  -CA "$install_root/service-plane-trust-roots.pem" \
  -CAkey "$tmp/service-plane-ca-key.pem" -CAcreateserial \
  -out "$tmp/service-plane-client-certificate.pem" >/dev/null 2>&1
remote_client_fingerprint=$(openssl x509 -in "$tmp/service-plane-client-certificate.pem" -outform DER | openssl dgst -sha256 -r | awk '{print $1}')
printf '%s\n' "{\"schema\":1,\"remote\":{\"enabled\":true,\"bind\":\"0.0.0.0:$remote_tls_port\",\"trust_roots\":\"/home/centurion/.centurion/service-plane-trust-roots.pem\",\"certificate\":\"/home/centurion/.centurion/service-plane-certificate.pem\",\"private_key\":\"/home/centurion/.centurion/service-plane-private-key.pem\",\"principals\":{\"$remote_client_fingerprint\":{\"principal\":\"installed-e2e-client\",\"scopes\":[\"run.start\"]}}}}" >"$install_root/service-plane.json"
chmod 0600 "$install_root/service-plane.json" \
  "$install_root/service-plane-trust-roots.pem" \
  "$install_root/service-plane-certificate.pem" \
  "$install_root/service-plane-private-key.pem"

cp "$fixture/tests/fakes/cliproxyapi.py" "$provider_context/cliproxyapi.py"
cat >"$provider_context/scenario.json" <<'JSON'
{
  "required_api_key": "centurion-dev",
  "models": [
    {"id":"gpt-5.4-mini","object":"model","owned_by":"openai"},
    {"id":"claude-opus-4-6","object":"model","owned_by":"anthropic"},
    {"id":"gemini-3-flash","object":"model","owned_by":"antigravity"}
  ],
  "responses": [
    {
      "request":{"method":"POST","path":"/v1/chat/completions"},
      "response":{"status":429,"headers":{"Content-Type":"application/json","Retry-After":"60"},"json":{"error":{"type":"rate_limit_error","message":"credential fixture quota"}}}
    },
    {
      "request":{"method":"POST","path":"/v1/chat/completions"},
      "response":{"status":200,"headers":{"Content-Type":"text/event-stream"},"stream":[
        {"id":"installed-tool-request","model":"claude-opus-4-6","choices":[{"index":0,"delta":{"tool_calls":[{"index":0,"id":"installed_read_once","type":"function","function":{"name":"workspace.read_file.v1","arguments":"{\"path\":\"note.txt\",\"offset\":0}"}}]},"finish_reason":"tool_calls"}],"usage":{"prompt_tokens":4,"completion_tokens":3,"total_tokens":7}},
        "[DONE]"
      ]}
    },
    {
      "request":{"method":"POST","path":"/v1/chat/completions"},
      "response":{"status":200,"headers":{"Content-Type":"text/event-stream"},"stream":[
        {"id":"installed-grounded-answer","model":"claude-opus-4-6","choices":[{"index":0,"delta":{"content":"installed grounded answer: installed workspace evidence"},"finish_reason":"stop"}],"usage":{"prompt_tokens":8,"completion_tokens":6,"total_tokens":14}},
        "[DONE]"
      ]}
    },
    {
      "request":{"method":"POST","path":"/v1/chat/completions"},
      "response":{"status":200,"headers":{"Content-Type":"text/event-stream"},"stream":[
        {"id":"installed-forbidden-tool-request","model":"gpt-5.4-mini","choices":[{"index":0,"delta":{"tool_calls":[{"index":0,"id":"call_forbidden","type":"function","function":{"name":"workspace.write_file.v1","arguments":"{}"}}]},"finish_reason":"tool_calls"}],"usage":{"prompt_tokens":4,"completion_tokens":3,"total_tokens":7}},
        "[DONE]"
      ]}
    },
    {
      "request":{"method":"POST","path":"/v1/chat/completions"},
      "response":{"status":200,"headers":{"Content-Type":"text/event-stream"},"stream":[
        {"id":"installed-post-restart-request","model":"gpt-5.4-mini","choices":[{"index":0,"delta":{"content":"installed post-restart answer"},"finish_reason":"stop"}],"usage":{"prompt_tokens":4,"completion_tokens":3,"total_tokens":7}},
        "[DONE]"
      ]}
    },
    {
      "request":{"method":"POST","path":"/v1/chat/completions"},
      "response":{"status":200,"headers":{"Content-Type":"text/event-stream"},"stream":[
        {"id":"installed-workflow-tool-request","model":"gpt-5.4-mini","choices":[{"index":0,"delta":{"tool_calls":[{"index":0,"id":"installed_workflow_read_once","type":"function","function":{"name":"workspace.read_file.v1","arguments":"{\"path\":\"note.txt\",\"offset\":0}"}}]},"finish_reason":"tool_calls"}],"usage":{"prompt_tokens":4,"completion_tokens":3,"total_tokens":7}},
        "[DONE]"
      ]}
    },
    {
      "request":{"method":"POST","path":"/v1/chat/completions"},
      "response":{"status":200,"headers":{"Content-Type":"text/event-stream"},"stream":[
        {"id":"installed-workflow-grounded-answer","model":"gpt-5.4-mini","choices":[{"index":0,"delta":{"content":"installed workflow grounded answer"},"finish_reason":"stop"}],"usage":{"prompt_tokens":8,"completion_tokens":4,"total_tokens":12}},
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

remote_tls_ready=0
for attempt in $(seq 1 100); do
  if openssl s_client -connect "127.0.0.1:$remote_tls_port" -tls1_3 \
    -CAfile "$install_root/service-plane-trust-roots.pem" \
    -cert "$tmp/service-plane-client-certificate.pem" \
    -key "$tmp/service-plane-client-key.pem" \
    -verify_return_error </dev/null >"$tmp/remote-tls.out" 2>&1 && \
    grep -E 'Verification: OK|Verify return code: 0 \(ok\)' "$tmp/remote-tls.out" >/dev/null; then
    remote_tls_ready=1
    break
  fi
  sleep 0.05
done
[ "$remote_tls_ready" = 1 ] || {
  cat "$tmp/remote-tls.out" >&2
  fail "installed remote TLS listener was not reachable through its loopback publication"
}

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

# The installed launcher alone owns the read/write bind and registration. The
# fixture root is isolated beneath this gate's temporary HOME and is never a
# parent of the checkout or any operator workspace.
stack workspace add "$workspace_root" --name 'Installed tool fixture' >"$tmp/workspace-add.out"
workspace_id=$(sed -n 's/^workspace_id: //p' "$tmp/workspace-add.out")
workspace_revision=$(sed -n 's/^revision: //p' "$tmp/workspace-add.out")
test -n "$workspace_id" && test "$workspace_revision" = 1
daemon_container=$(docker ps --all --quiet \
  --filter "label=com.docker.compose.project=$project" \
  --filter label=com.docker.compose.service=centuriond)
python3 - "$daemon_container" "$workspace_root" "$workspace_id" "$install_root/workspaces/compose.json" <<'PY'
import json, pathlib, subprocess, sys, time
container, source, workspace_id, override_path = sys.argv[1:]
for _ in range(300):
    state = json.loads(subprocess.check_output(["docker", "inspect", container]))[0]["State"]
    if state.get("Health", {}).get("Status") == "healthy": break
    if not state.get("Running", False): raise SystemExit("workspace recreation stopped the installed daemon")
    time.sleep(0.05)
else: raise SystemExit("workspace recreation did not restore daemon health")
override = json.loads(pathlib.Path(override_path).read_text())
volume = next(item for item in override["services"]["centuriond"]["volumes"]
              if item["target"] == f"/workspaces/{workspace_id}")
if volume != {"bind": {"create_host_path": False}, "read_only": False,
              "source": source, "target": f"/workspaces/{workspace_id}", "type": "bind"}:
    raise SystemExit("installed workspace is not one exact read/write long-form bind")
PY

python3 - "$install_root/bin/centurion" "$install_root" "$tmp/preflight-repl.log" <<'PY'
import os, pathlib, pty, select, sys, time
cli, config, log_path = sys.argv[1:]
pid, descriptor = pty.fork()
if pid == 0:
    os.execv(cli, ["centurion", "repl", "--config-dir", config])
output = bytearray(); deadline = time.monotonic() + 60
steps = [
    (b"connected session", b"/help\r"),
    (b"/interaction answer <interaction-id> <answer>", b"/models list\r"),
    (b"catalog revision", b"/models explain anthropic/claude-opus-4-6\r"),
    (b"model explanation:", b"/models select openai/gpt-5.4\r"),
    (b"model selection: pinned (openai/gpt-5.4)", b"blocked pin probe\r"),
    # A recoverable chat rejection deliberately restores the submitted editor
    # line. Ctrl-C clears it before the next independent command.
    (b"chat is blocked by the daemon's current model readiness", b"\x03/models select anthropic/claude-opus-4-6\r"),
    (b"model selection: pinned (anthropic/claude-opus-4-6)", b"/models select auto\r"),
    (b"model selection: auto", b"/models refresh\r"),
    (b"model refresh: succeeded (3 discovered, 3 qualified)", b"/quit\r"),
]
sent = 0
try:
    while time.monotonic() < deadline:
        readable, _, _ = select.select([descriptor], [], [], 0.1)
        if readable:
            try: chunk = os.read(descriptor, 65536)
            except OSError: break
            if not chunk: break
            output.extend(chunk)
        if sent < len(steps) and steps[sent][0] in output:
            os.write(descriptor, steps[sent][1]); sent += 1
        if sent == len(steps):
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
required = [
    b"/models refresh",
    b"] models:",
    b"anthropic/claude-opus-4-6",
    b"model explanation:",
    b"model selection: pinned (openai/gpt-5.4)",
    b"chat is blocked by the daemon's current model readiness",
    b"model selection: pinned (anthropic/claude-opus-4-6)",
    b"model selection: auto",
    b"model refresh: succeeded (3 discovered, 3 qualified)",
]
if sent != len(steps) or any(needle not in output for needle in required):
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
workflow_sent = False
try:
    while time.monotonic() < deadline:
        readable, _, _ = select.select([descriptor], [], [], 0.1)
        if readable:
            try: chunk = os.read(descriptor, 65536)
            except OSError: break
            if not chunk: break
            output.extend(chunk)
        match = re.search(rb"connected session ([0-9a-f-]{36})", output)
        if match and b"centurion> " in output and not workflow_sent:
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

"$install_root/bin/centurion" workspace list --config-dir "$install_root" >"$tmp/workspace-list.out"
grep -F "workspace_id: $workspace_id" "$tmp/workspace-list.out" >/dev/null
grep -F 'mount_mode: WORKSPACE_MOUNT_MODE_READ_WRITE' "$tmp/workspace-list.out" >/dev/null
"$install_root/bin/centurion" workspace select --config-dir "$install_root" --session "$session_id" \
  --id "$workspace_id" --revision "$workspace_revision" >"$tmp/workspace-select.out"
grep -F "selected_workspace_id: $workspace_id" "$tmp/workspace-select.out" >/dev/null

python3 - "$install_root/bin/centurion" "$install_root" "$session_id" "$tmp/tui.log" <<'PY'
import fcntl, os, pathlib, pty, select, signal, struct, sys, termios, time
cli, config, session_id, log_path = sys.argv[1:]
pid, descriptor = pty.fork()
if pid == 0: os.execv(cli, ["centurion", "tui", "--config-dir", config, "--session", session_id])
fcntl.ioctl(descriptor, termios.TIOCSWINSZ, struct.pack("HHHH", 30, 100, 0, 0))
output = bytearray(); deadline = time.monotonic() + 45
picker_opened = picker_refreshed = picker_closed = False
refresh_offset = 0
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
        if b"Ctrl-P models" in output and not picker_opened:
            os.write(descriptor, b"\x10"); picker_opened = True
        if picker_opened and b"Ctrl-D refresh" in output and not picker_refreshed:
            os.write(descriptor, b"\x04"); picker_refreshed = True; refresh_offset = len(output)
        if picker_refreshed and b"ready" in output[refresh_offset:] and not picker_closed:
            os.write(descriptor, b"\x10"); picker_closed = True
        if picker_closed and b"/workflow run" in output and b"RUN_STATUS_COMPLETED" in output and not detached:
            # Ctrl-Q is the shipped/documented dedicated TUI detach control.
            os.write(descriptor, b"\x11"); detached = True
        ended, status = os.waitpid(pid, os.WNOHANG)
        if ended:
            reaped = True
            if os.waitstatus_to_exitcode(status) != 0:
                raise SystemExit("installed TUI failed")
            if not (picker_opened and picker_refreshed and picker_closed and detached):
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

# Complete one grounded tool continuation, then model an abrupt client loss.
# The daemon restart below crosses the shipped container boundary only after
# the provider effect is terminal; the host-native crash matrix separately
# proves the narrower safe pre-continuation exact-reuse boundary.
python3 - "$install_root/bin/centurion" "$install_root" "$session_id" "$tmp/restart-repl.log" <<'PY'
import os, pathlib, pty, select, signal, sys, time
cli, config, session_id, log_path = sys.argv[1:]
pid, descriptor = pty.fork()
if pid == 0: os.execv(cli, ["centurion", "repl", "--config-dir", config, "--session", session_id])
output = bytearray(); deadline = time.monotonic() + 45
chat_sent = completed = False
while time.monotonic() < deadline:
    readable, _, _ = select.select([descriptor], [], [], 0.1)
    if readable:
        try: chunk = os.read(descriptor, 65536)
        except OSError: break
        if not chunk: break
        output.extend(chunk)
        pathlib.Path(log_path).write_bytes(output)
    if b"connected session" in output and b"centurion> " in output and not chat_sent:
        os.write(descriptor, b"what evidence is in note.txt?\r"); chat_sent = True
    if b"installed grounded answer: installed workspace evidence" in output:
        completed = True
        os.kill(pid, signal.SIGKILL); os.waitpid(pid, 0); break
else: raise SystemExit("installed grounded tool continuation did not complete")
pathlib.Path(log_path).write_bytes(output); os.close(descriptor)
if not completed: raise SystemExit("installed grounded answer was not visible before disconnect")
PY

docker restart "$daemon_container" >/dev/null
python3 - "$daemon_container" <<'PY'
import json, subprocess, sys, time
container = sys.argv[1]
for _ in range(400):
    state = json.loads(subprocess.check_output(["docker", "inspect", container]))[0]["State"]
    if state.get("Health", {}).get("Status") == "healthy": raise SystemExit(0)
    if not state.get("Running", False): raise SystemExit("restarted installed daemon exited")
    time.sleep(0.05)
raise SystemExit("restarted installed daemon did not become healthy")
PY

python3 - "$install_root/bin/centurion" "$install_root" "$session_id" "$tmp/final-repl.log" <<'PY'
import os, pathlib, pty, select, sys, time
cli, config, session_id, log_path = sys.argv[1:]
pid, descriptor = pty.fork()
if pid == 0: os.execv(cli, ["centurion", "repl", "--config-dir", config, "--session", session_id])
output = bytearray(); deadline = time.monotonic() + 60
forbidden_sent = final_sent = workflow_sent = runs_sent = quit_sent = False
workflow_started = None
while time.monotonic() < deadline:
    readable, _, _ = select.select([descriptor], [], [], 0.1)
    if readable:
        try: chunk = os.read(descriptor, 65536)
        except OSError: break
        if not chunk: break
        output.extend(chunk)
        pathlib.Path(log_path).write_bytes(output)
    if b"installed grounded answer: installed workspace evidence" in output and not forbidden_sent:
        os.write(descriptor, b"attempt a forbidden write tool\r"); forbidden_sent = True
    if forbidden_sent and b"CONSOLE_TURN_STATUS_FAILED" in output and not final_sent:
        os.write(descriptor, b"chat after daemon restart\r"); final_sent = True
    if b"installed post-restart answer" in output and not workflow_sent:
        os.write(descriptor, b"/workflow run 00000000-0000-7000-8000-0000000000c5 '{\"prompt\":\"read-note\"}'\r")
        workflow_sent = True; workflow_started = time.monotonic()
    if workflow_sent and not runs_sent and time.monotonic() - workflow_started > 1:
        os.write(descriptor, b"/run list\r"); runs_sent = True
    if runs_sent and b"/run list" in output and b"RUN_STATUS_COMPLETED" in output and not quit_sent:
        os.write(descriptor, b":close\r"); quit_sent = True
    if quit_sent:
        ended, status = os.waitpid(pid, os.WNOHANG)
        if ended:
            if os.waitstatus_to_exitcode(status) != 0: raise SystemExit("final REPL failed")
            break
else: raise SystemExit("post-restart grounded, rejection, or run-status scenario timed out")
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
if len(chat) != 7:
    raise SystemExit(f"expected seven installed chat requests, observed {len(chat)}")
if any(request["headers"].get("authorization") != "<redacted>" for request in provider):
    raise SystemExit("installed discovery or chat request was not authenticated")
expected_models = ["gpt-5.4-mini", "claude-opus-4-6", "claude-opus-4-6",
                   "gpt-5.4-mini", "gpt-5.4-mini", "gpt-5.4-mini", "gpt-5.4-mini"]
if [request["json"].get("model") for request in chat] != expected_models:
    raise SystemExit("installed Auto fallback or later frozen model sequence changed")
for request in chat:
    tools = request["json"].get("tools")
    names = [item.get("function", {}).get("name") for item in tools or []]
    if names != ["workspace.read_file.v1"]:
        raise SystemExit(f"installed model authority was not exactly the read tool: {names!r}")
continuation = chat[2]["json"].get("messages", [])
tool_messages = [item for item in continuation if item.get("role") == "tool"]
if len(tool_messages) != 1 or "installed workspace evidence" not in tool_messages[0].get("content", ""):
    raise SystemExit("installed continuation omitted the exact grounded tool result")
workflow_continuation = chat[6]["json"].get("messages", [])
workflow_tool_messages = [item for item in workflow_continuation if item.get("role") == "tool"]
if len(workflow_tool_messages) != 1 or "installed workspace evidence" not in workflow_tool_messages[0].get("content", ""):
    raise SystemExit("installed workflow continuation omitted the exact grounded tool result")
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
  AND snapshot.discovered_count = 3
  AND snapshot.qualified_count = 3
  AND snapshot.unqualified_count = 0
""").fetchall()
if len(active) != 1:
    raise SystemExit("installed restart did not publish exactly one complete active generation")
generation_id, active_snapshot = active[0]
if one(f"SELECT count(*) FROM model_qualified_routes WHERE generation_id = '{generation_id}'") != 3:
    raise SystemExit("active installed generation does not contain three complete provider routes")
providers = one(f"SELECT count(DISTINCT provider) FROM model_qualified_routes WHERE generation_id = '{generation_id}'")
if providers != 3:
    raise SystemExit("installed qualification did not retain OpenAI, Anthropic, and Antigravity")
attempts = database.execute("""
SELECT status, failure_class, endpoint_adapter, registry_entry_version,
       registry_generation, discovery_snapshot_id, qualification_hash
FROM model_attempts ORDER BY started_at, ordinal
""").fetchall()
if len(attempts) != 7:
    raise SystemExit(f"expected seven installed model attempts, observed {len(attempts)}")
if any(row["registry_entry_version"] != "1" or
       not row["registry_generation"].startswith("centurion-interactive-chat-sha256-") or
       len(row["registry_generation"]) != len("centurion-interactive-chat-sha256-") + 64 or
       len(row["qualification_hash"] or "") != 64 for row in attempts):
    raise SystemExit("installed model attempt lost frozen qualification provenance")
if attempts[0]["status"] != "failed" or attempts[0]["failure_class"] != "rate_limited_long":
    raise SystemExit("installed preferred route did not retain the Auto fallback cause")
if attempts[1]["endpoint_adapter"] != "anthropic-via-openai-chat-completions-v1":
    raise SystemExit("installed Auto fallback did not cross to the frozen Anthropic route")
if not any(row["discovery_snapshot_id"] != active_snapshot for row in attempts[:-1]):
    raise SystemExit("pre-restart attempts did not retain their historical discovery generation")
if attempts[-1]["discovery_snapshot_id"] != active_snapshot or attempts[-1]["status"] != "completed":
    raise SystemExit("post-restart turn did not use the newly committed active generation")
tool_failures = [row for row in attempts if row["failure_class"] == "unknown_tool"]
if len(tool_failures) != 1 or tool_failures[0]["status"] != "failed":
    raise SystemExit("write-capable installed tool request was not rejected before response commitment")
if one("SELECT count(*) FROM console_turns WHERE status = 'failed' AND response_entry_id IS NULL") != 1:
    raise SystemExit("rejected tool turn produced a durable transcript response")
if one("SELECT count(*) FROM console_entries WHERE kind = 'assistant_output'") != 2:
    raise SystemExit("installed transcript response count does not match the two successful turns")
if one("SELECT count(*) FROM console_model_selections WHERE mode = 'pinned' AND provider = 'openai' AND model = 'gpt-5.4'") != 1:
    raise SystemExit("installed unavailable trusted pin was not durably retained")
if one("SELECT count(*) FROM console_model_selections WHERE mode = 'pinned' AND provider = 'anthropic' AND model = 'claude-opus-4-6'") != 1:
    raise SystemExit("installed selectable multi-provider pin was not durably retained")
workspace = database.execute("""
SELECT registration_mode, mount_mode, status FROM workspaces
WHERE registration_mode = 'installed_stack'
""").fetchall()
if len(workspace) != 1 or tuple(workspace[0]) != ("installed_stack", "read_write", "active"):
    raise SystemExit("installed registration lost its active read/write mapping projection")
calls = database.execute("""
SELECT status, result_json, retention_status, audit_hold FROM tool_calls
""").fetchall()
if len(calls) != 2 or any(row["status"] != "tool_succeeded" for row in calls):
    raise SystemExit("installed interactive and workflow agents did not retain two terminal logical reads")
if any("installed workspace evidence" not in (row["result_json"] or "") for row in calls):
    raise SystemExit("installed terminal tool results lost their exact workspace bytes")
if any(row["retention_status"] != "retained" or row["audit_hold"] != 0 for row in calls):
    raise SystemExit("replay-required installed result was implicitly pruned or reclassified")
if one("SELECT count(*) FROM tool_call_attempts") != 2:
    raise SystemExit("daemon restart repeated a completed installed filesystem read")
if one("SELECT count(*) FROM tool_definitions WHERE capability LIKE '%write%' OR effect_class <> 'idempotent_read'") != 0:
    raise SystemExit("installed registry exposed a write-capable or non-read model tool")
parity = one("""
SELECT count(*) FROM agent_sessions AS agent
JOIN workflow_runs AS run ON run.id = agent.run_id
JOIN workflow_definitions AS definition ON definition.id = run.definition_id
JOIN agent_tool_snapshots AS snapshot ON snapshot.session_id = agent.id
JOIN agent_tool_snapshot_entries AS entry ON entry.snapshot_id = snapshot.id
JOIN tool_definitions AS tool ON tool.id = entry.tool_definition_id
WHERE definition.name = 'interactive.chat.turn'
  AND tool.name = 'workspace.read_file.v1'
""")
if parity != 3:
    raise SystemExit(f"interactive turns did not use the workflow-owned agent admission and exact snapshot path: {parity}")
workflow_parity = database.execute("""
SELECT definition.id, definition.version, snapshot.context_kind, snapshot.turn_id,
       snapshot.selected_entry_count, snapshot.compiler_name, session.model_profile,
       session.maximum_model_attempts, session.maximum_model_tokens, activity.command_key,
       (turn.console_turn_id IS NULL), json_extract(checkpoint.checkpoint_json, '$.routing.mode'),
       count(entry.ordinal) AS tool_count
FROM agent_sessions AS session
JOIN workflow_runs AS run ON run.id = session.run_id
JOIN workflow_definitions AS definition ON definition.id = run.definition_id
JOIN activities AS activity ON activity.id = session.activity_id
JOIN agent_context_snapshots AS snapshot ON snapshot.id = session.context_snapshot_id
JOIN agent_turns AS turn ON turn.session_id = session.id
JOIN agent_turn_checkpoints AS checkpoint ON checkpoint.id = turn.initial_checkpoint_id
JOIN agent_tool_snapshots AS tools ON tools.session_id = session.id
LEFT JOIN agent_tool_snapshot_entries AS entry ON entry.snapshot_id = tools.id
WHERE definition.id = '00000000-0000-7000-8000-0000000000c5'
  AND definition.name = 'builtin.workflow-agent'
GROUP BY session.id
""").fetchall()
if len(workflow_parity) != 1 or tuple(workflow_parity[0]) != (
    "00000000-0000-7000-8000-0000000000c5", 2, "workflow_run", None, 0,
    "workflow-activity-input", "workflow.agent.default", 2, 4096, "workflow.agent.run", 1,
    "workflow", 1
):
    raise SystemExit(f"installed workflow agent lost generalized context, routing, or tool parity: {workflow_parity!r}")
if one("SELECT count(*) FROM model_attempts WHERE turn_routing_snapshot_id IS NULL") != 2:
    raise SystemExit("installed workflow routing gained console selection provenance")
if one("SELECT count(*) FROM workflow_runs AS run JOIN workflow_definitions AS definition ON definition.id = run.definition_id WHERE definition.name = 'builtin.fake-echo' AND run.status = 'completed'") != 1:
    raise SystemExit("existing non-chat workflow capability did not remain available")
database.close()
PY

if grep -F 'credential fixture quota' "$tmp"/*.log >/dev/null 2>&1 ||
   grep -F 'centurion-dev' "$tmp"/*.log >/dev/null 2>&1; then
  fail "installed model surfaces leaked a raw provider error or bearer credential"
fi

# Closing the console released the selection fence. Bring the stopped daemon
# back, remove through the same launcher-owned lifecycle, and prove both the
# Compose projection and durable registration are disabled without disturbing
# the retained tool result inspected above.
stack up >"$tmp/stack-restart-for-remove.log" 2>&1
stack workspace remove "$workspace_id" >"$tmp/workspace-remove.out"
grep -F "workspace_id: $workspace_id" "$tmp/workspace-remove.out" >/dev/null
grep -F 'status: WORKSPACE_STATUS_DISABLED' "$tmp/workspace-remove.out" >/dev/null
WORKSPACE_MODEL=$install_root/workspaces/mappings.json WORKSPACE_ID=$workspace_id python3 - <<'PY'
import json, os, pathlib
entries = json.loads(pathlib.Path(os.environ["WORKSPACE_MODEL"]).read_text())["mappings"]
if any(item["workspace_id"] == os.environ["WORKSPACE_ID"] for item in entries):
    raise SystemExit("installed remove retained the workspace mapping")
PY
"$install_root/bin/centurion" workspace list --config-dir "$install_root" >"$tmp/workspace-list-removed.out"
grep -F "workspace_id: $workspace_id" "$tmp/workspace-list-removed.out" >/dev/null
grep -F 'status: WORKSPACE_STATUS_DISABLED' "$tmp/workspace-list-removed.out" >/dev/null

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
echo "OK: installed workspace add/select/remove uses an exact isolated read/write Compose bind and durable lifecycle"
echo "OK: installed chat advertises only the read tool, grounds its answer in workspace bytes, and rejects a write tool"
echo "OK: workflow-owned admission, exact snapshots, retained results, and non-chat workflow execution remain durable"
echo "OK: REPL/TUI handoff, abrupt disconnect, Compose restart, reattach, and later-generation chat succeed"
echo "OK: installed model list/explain/select, pin blocking, open-picker refresh, three-provider qualification, and Auto fallback are credential-free and redacted"
echo "OK: ordinary down and asset removal preserve synthetic provider/database state and canonical Centurion identities"
echo "All 6 installed interactive workspace scenarios passed"
