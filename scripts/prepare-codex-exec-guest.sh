#!/bin/sh
# Prepare the single-use Docker guest for the fixed Codex exec qualification.
set -eu
umask 077
case "${1:-exec}" in
    exec|red|count|green) guest_name="centurion-colours-codex-${1:-exec}" ;;
    *) echo 'Usage: prepare-codex-exec-guest.sh [exec|red|count|green]' >&2; exit 2 ;;
esac
dir=$(mktemp -d)
trap 'rm -rf "$dir"' EXIT
curl -fsSL 'https://raw.githubusercontent.com/moby/profiles/a0fa70805f742f7da15b367770d802ea2a86c68b/seccomp/default.json' -o "$dir/base.json"
python3 - "$dir" <<'PY'
import hashlib
import json
import sys
from pathlib import Path

directory = Path(sys.argv[1])
source = (directory / "base.json").read_bytes()
if hashlib.sha256(source).hexdigest() != "3320527d4568265ac97a077609b1bfd4cfd0d789eeb9239b7e094b1526675406":
    sys.exit("Unexpected Moby seccomp profile")
profile = json.loads(source)
profile["syscalls"].extend([
    {"names": ["unshare", "mount", "umount2", "pivot_root"], "action": "SCMP_ACT_ALLOW"},
    {"names": ["clone"], "action": "SCMP_ACT_ALLOW", "args": [
        {"index": 0, "op": "SCMP_CMP_MASKED_EQ", "value": 0x10000000, "valueTwo": 0x10000000},
    ]},
])
(directory / "codex.json").write_text(json.dumps(profile))
PY
endpoint=$(docker context inspect --format '{{.Endpoints.docker.Host}}' "$(docker context show)")
if [ -z "${DOCKER_CONTEXT:-}" ]; then endpoint=${DOCKER_HOST:-$endpoint}; fi
case "$endpoint" in unix:///*) ;; *) echo 'Select a local Docker Unix socket.' >&2; exit 1 ;; esac
unset DOCKER_CONTEXT
export DOCKER_HOST="$endpoint"
id=$(docker run -d --pull=never --name "$guest_name" --user 1000:1000 --init \
    --read-only --log-driver none --memory 1g --network bridge --cap-drop ALL \
    --security-opt no-new-privileges --security-opt "seccomp=$dir/codex.json" \
    --tmpfs /fixture:rw,nosuid,nodev,noexec,uid=1000,gid=1000,mode=0700,size=16m \
    --tmpfs /home/node:rw,nosuid,nodev,noexec,uid=1000,gid=1000,mode=0700,size=128m \
    --tmpfs /tmp:rw,nosuid,nodev,noexec,mode=1777,size=64m \
    sha256:c57a94e963b6a97d7e1d5f17bd8e84103d3b13b88cb68bb80fd95aa303a2b151 /bin/sleep infinity)
docker exec "$id" mkdir -m 700 /home/node/codex
docker exec "$id" node -e 'require("fs").writeFileSync("/home/node/codex-ca-bundle.pem", require("tls").rootCertificates.join("\n")+"\n", {mode:0o600})'
printf '%s\n' "$id"
