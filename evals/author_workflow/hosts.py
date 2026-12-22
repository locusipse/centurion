"""The commands of the two hosts: what `claude -p` and `codex exec` are given for one trial.

Neither is run here; live.py runs them. Claude Code may edit and write only in the trial's `out/` and `work/` (Write
makes the folders it needs), and run read-only commands, `centurion` through the trial's wrapper and, for a translation
case, the translator. A program it runs writes where it is told, so the runner compares the files outside the trial
afterwards (see live.py). Codex runs in the workspace-write sandbox with `work/` and `out/` writable and the network
off. Neither is given a key: they run as the operator is signed in.
"""
import json
import os

from . import cases

CLAUDE_TOOLS = ["Read", "Glob", "Grep", "Skill"]
# Commands, as Claude Code permission patterns. Each runs alone: Claude Code matches the whole command.
CLAUDE_BASH = ["Bash(ls:*)", "Bash(cat:*)", "Bash(diff:*)", "Bash(cmp:*)",
               "Bash(git status:*)", "Bash(git log:*)", "Bash(git diff:*)"]
KEY_VARIABLES = ("ANTHROPIC_API_KEY", "ANTHROPIC_AUTH_TOKEN", "OPENAI_API_KEY", "CODEX_API_KEY",
                 "CLAUDE_CODE_OAUTH_TOKEN")
GIT_VARIABLES = ("GIT_DIR", "GIT_WORK_TREE", "GIT_INDEX_FILE", "GIT_COMMON_DIR", "GIT_OBJECT_DIRECTORY")
DEFAULT_ENDPOINT = "http://127.0.0.1:4318"

BASH_RULE = ("Run each shell command in its own Bash call, alone: no cd, no ; or && and no pipes, and no variable "
             "assignment before the command. Run `centurion` only through the path the packet names. Read files with "
             "the Read tool and write them with Write.")


def run_environment(env):
    """The environment a host runs in: no key, nothing that points git at a repository."""
    return {k: v for k, v in env.items() if k not in KEY_VARIABLES and k not in GIT_VARIABLES}


def telemetry_env(env, tag):
    """The OpenTelemetry variables of one trial. The endpoint is the caller's: `eval.run=<tag>` is added to the
    resource attributes so the trial is found in the stack."""
    out = dict(env)
    out["CLAUDE_CODE_ENABLE_TELEMETRY"] = "1"
    out.setdefault("OTEL_METRICS_EXPORTER", "otlp")
    out.setdefault("OTEL_LOGS_EXPORTER", "otlp")
    out.setdefault("OTEL_TRACES_EXPORTER", "otlp")
    out.setdefault("OTEL_EXPORTER_OTLP_PROTOCOL", "http/protobuf")
    out.setdefault("CLAUDE_CODE_ENHANCED_TELEMETRY_BETA", "1")
    kept = [kv for kv in env.get("OTEL_RESOURCE_ATTRIBUTES", "").split(",") if kv and not kv.startswith("eval.run=")]
    out["OTEL_RESOURCE_ATTRIBUTES"] = ",".join(kept + ["eval.run=" + tag])
    return out


def codex_otel(env, tag):
    """The -c options that send Codex's logs to the endpoint, tagged with eval.run."""
    endpoint = env["OTEL_EXPORTER_OTLP_ENDPOINT"].rstrip("/")
    return ["-c", 'otel.environment="%s"' % tag.replace('"', ""), "-c", "otel.log_user_prompt=false",
            "-c", 'otel.exporter={otlp-http={endpoint="%s/v1/logs",protocol="binary"}}' % endpoint]


def skill_prompt(case, trial, host, packet):
    """What the host is told: the skill is named, the packet follows, nobody answers a question."""
    if host == "claude":
        use = "Use the author-workflow skill. " + BASH_RULE
    else:
        use = "Read %s in full and follow it; it links the references it needs." % os.path.join(
            cases.SKILL, "SKILL.md")
    return "\n".join([
        use,
        "Nobody can answer a question during this run: where the skill would ask, state your assumption in the "
        "handoff.", "Do not commit anything.", "", packet])


def claude_command(prompt, trial, case, budget_usd, model=None):
    """Reads and searches are free; Edit and Write only in the trial's out/ and work/; Bash only the listed commands
    and the trial's `centurion` (and the translator for a translation case). Any other tool is denied (dontAsk)."""
    folders = [os.path.realpath(os.path.join(trial, d)) for d in ("out", "work")]
    writes = ["%s(/%s/**)" % (tool, d) for d in folders for tool in ("Edit", "Write")]
    bash = list(CLAUDE_BASH) + ["Bash(%s:*)" % os.path.join(os.path.realpath(trial), "tools", "centurion")]
    if case.translate:
        bash.append("Bash(python3 %s:*)" % os.path.join(cases.SKILL, "translate", "js2lua.py"))
    cmd = ["claude", "-p", "--plugin-dir", cases.PLUGIN, "--permission-mode", "dontAsk",
           "--allowedTools", *CLAUDE_TOOLS, *bash, *writes,
           "--add-dir", cases.PLUGIN, "--add-dir", os.path.join(cases.ROOT, "src", "host", "testdata"),
           "--setting-sources", "local", "--strict-mcp-config", "--no-session-persistence",
           "--max-budget-usd", "%g" % budget_usd, "--output-format", "json"]
    if model:
        cmd += ["--model", model]
    return cmd + [prompt]


def codex_command(prompt, trial, logs, env, tag, model=None):
    """The workspace-write sandbox: `work/` is the folder it starts in and `out/` is added; /tmp and $TMPDIR are not
    writable and the network is off."""
    cmd = ["codex", "exec", "--ignore-user-config"]
    if model:
        cmd += ["-m", model]
    cmd += ["-c", 'approval_policy="never"', "-s", "workspace-write", "-C", os.path.join(trial, "work"),
            "--add-dir", os.path.join(trial, "out"),
            "-c", "sandbox_workspace_write.exclude_slash_tmp=true",
            "-c", "sandbox_workspace_write.exclude_tmpdir_env_var=true",
            "-c", "sandbox_workspace_write.network_access=false"]
    cmd += codex_otel(env, tag)
    cmd += ["--skip-git-repo-check", "--ephemeral", "--json", "-o", os.path.join(logs, "last.txt"), prompt]
    return cmd


def codex_tokens(stdout):
    """The tokens Codex's JSONL events report so far: the sum of input and output tokens of each completed turn
    (cached input included in input)."""
    total = 0
    for line in stdout.splitlines():
        try:
            event = json.loads(line)
        except ValueError:
            continue
        if isinstance(event, dict) and event.get("type") == "turn.completed":
            usage = event.get("usage") or {}
            total += int(usage.get("input_tokens", 0) or 0) + int(usage.get("output_tokens", 0) or 0)
    return total


def claude_cost(stdout):
    """The `total_cost_usd` of a `claude -p --output-format json` result, or 0."""
    try:
        data = json.loads(stdout)
    except ValueError:
        return 0.0
    return float(data.get("total_cost_usd") or 0) if isinstance(data, dict) else 0.0
