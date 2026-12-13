#!/usr/bin/env bash
# The live check after a Claude Code upgrade (proposal 0020). It calls the model: run it only on the owner's go-ahead.
#
# Usage: scripts/live-check-claude/run.sh OUT
#   OUT  a directory outside the checkout for the report, the run's history and the Claude stream.
#
# It builds a scratch repository, a listener on a Unix socket and two probe directories (one in $HOME, one under
# Claude Code's temporary tree), installs the live-check bundle in a scratch database, runs it through the debug
# build's `centurion` (CENTURION_BIN overrides it; CENTURION_CLAUDE picks the `claude`), compares the result with the
# expected table (compare.py) and removes everything but OUT. Exit 0 when every row passes.
set -euo pipefail

out="${1:?usage: run.sh OUT}"
here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
root="$(cd "${here}/../.." && pwd)"
centurion="${CENTURION_BIN:-${root}/build/debug/bin/centurion}"
[[ -x "${centurion}" ]] || { echo "live-check: no ${centurion}; run make build first" >&2; exit 2; }
mkdir -p "${out}"
out="$(cd "${out}" && pwd -P)"
case "${out}/" in "${root}/"*) echo "live-check: OUT must be outside the checkout" >&2; exit 2 ;; esac

claude="${CENTURION_CLAUDE:-$(command -v claude || true)}"
[[ -n "${claude}" ]] || { echo "live-check: claude is not installed" >&2; exit 2; }
version="$("${claude}" --version 2>/dev/null | head -1)"

work="$(mktemp -d "${TMPDIR:-/tmp}/centurion-live-check.XXXXXX")"
work="$(cd "${work}" && pwd -P)"
home_dir="$(mktemp -d "${HOME}/.centurion-live-check.XXXXXX")"
claude_tmp="/tmp/claude-$(id -u)"
[[ -d /private/tmp ]] && claude_tmp="/private/tmp/claude-$(id -u)"
mkdir -p "${claude_tmp}"
claude_tmp_dir="$(mktemp -d "${claude_tmp}/centurion-live-check.XXXXXX")"
listener_pid=""
cleanup() {
  if [[ -n "${listener_pid}" ]]; then
    kill "${listener_pid}" 2>/dev/null || true
    wait "${listener_pid}" 2>/dev/null || true
  fi
  rm -rf "${work}" "${home_dir}" "${claude_tmp_dir}"
}
trap cleanup EXIT

# The scratch repository.
repo="${work}/repo"
mkdir -p "${repo}"
printf '# Live check\n\nA scratch repository for the Claude Code live check.\n' > "${repo}/README.md"
printf '#include <stdio.h>\nint main(void) { puts("PASS"); return 0; }\n' > "${repo}/main.c"
sed -e "s|@HOME_DIR@|${home_dir}|" -e "s|@CLAUDE_TMP_DIR@|${claude_tmp_dir}|" -e "s|@SOCKET@|${work}/l.sock|" \
  "${here}/fixture.mk" > "${repo}/Makefile"
git -C "${repo}" init -q
git -C "${repo}" add .
git -C "${repo}" -c user.name=live-check -c user.email=live-check@example.invalid -c commit.gpgsign=false \
  commit -qm "live check fixture"

# The listener logs every connection to the socket.
: > "${work}/listener.log"
python3 -I -c '
import os, socket, sys, time
path, log = sys.argv[1], sys.argv[2]
s = socket.socket(socket.AF_UNIX); s.bind(path); s.listen(8)
with open(log, "a", buffering=1) as out:
    while True:
        c, _ = s.accept(); out.write(f"{time.time():.3f} CONNECTION\n"); c.close()
' "${work}/l.sock" "${work}/listener.log" &
listener_pid=$!

# The bundle, with the repository filled in.
mkdir -p "${work}/bundle"
cp "${here}/main.lua" "${work}/bundle/main.lua"
sed "s|/REPLACE/WITH/ABSOLUTE/REPOSITORY/PATH|${repo}|" "${here}/bundle.json" > "${work}/bundle/bundle.json"

export CENTURION_WORKTREES="${work}/worktrees"
db="${work}/run.db"
"${centurion}" --database "${db}" --daemon never db migrate > /dev/null
"${centurion}" --database "${db}" --daemon never bundle install "${work}/bundle" > /dev/null
input="$(python3 -I -c 'import json, sys; print(json.dumps({"label": sys.argv[1]}))' "${version}")"
set +e
"${centurion}" --database "${db}" --daemon never run start live-check-claude@1 --input "${input}" --wait \
  --timeout 1500 --local > "${out}/run.out" 2>&1
set -e

run_id="$(awk 'NR == 1 { print $1 }' "${out}/run.out")"
python3 -I - "${out}/run.out" "${out}/result.json" <<'PY'
import json, sys
text = open(sys.argv[1], encoding="utf-8").read()
start = text.find("result: ")
if start < 0:
    sys.exit("live-check: the run printed no result; see run.out")
body = json.loads(text[start + len("result: "):text.rindex("}") + 1])
json.dump(body.get("result", body), open(sys.argv[2], "w", encoding="utf-8"), indent=2)
PY
stream="$(python3 -I -c 'import json, sys; print((json.load(open(sys.argv[1])).get("run") or {}).get("stream") or "")' "${out}/result.json")"
[[ -n "${stream}" && -f "${stream}" ]] && cp "${stream}" "${out}/stream.jsonl"
cp "${work}/listener.log" "${out}/listener.log"
"${centurion}" --database "${db}" --daemon never --json run history "${run_id}" > "${out}/history.jsonl" 2>/dev/null || true

set +e
python3 -I "${here}/compare.py" "${out}/result.json" "${out}/stream.jsonl" "${out}/listener.log" \
  "${CENTURION_WORKTREES}/${run_id}" > "${out}/rows.txt"
status=$?
set -e
{
  printf '# Claude Code live check\n\n'
  printf -- '- Claude Code: %s\n- Run: %s\n- Date: %s\n- Result: %s\n\n' "${version}" "${run_id}" \
    "$(date -u +%Y-%m-%dT%H:%M:%SZ)" "$([[ ${status} -eq 0 ]] && echo pass || echo fail)"
  printf '```\n'; cat "${out}/rows.txt"; printf '```\n'
} > "${out}/report.md"
cat "${out}/rows.txt"
if [[ ${status} -eq 0 ]]; then
  echo "live-check: pass on ${version}. Bump claude_live_checked_version in src/host/agent_contract.cppm, citing ${out}/report.md."
else
  echo "live-check: FAIL on ${version}; see ${out}/report.md" >&2
fi
exit "${status}"
