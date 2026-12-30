"""Live runs: one trial of the skill on a host, graded with the same graders.

THIS CALLS MODELS AND COSTS MONEY. It refuses to run unless asked twice over: the flag --live, and a plan that fits
its ceilings. --dry-run prints the plan and the commands and calls nothing.

    python3 -m evals.author_workflow live --live --host all --runs 1 --max-usd 25 --out <folder outside any checkout>

Ceilings, all checked before anything starts:

    --max-usd N         the most the Claude trials of the plan may cost in all (default 25); each Claude trial is
                        started with `--max-budget-usd` set to --trial-usd (default 5, and no more is accepted), so
                        the plan costs at most trials x --trial-usd
    --max-tokens N      the most tokens one Codex trial may use (default 2,000,000, and no more is accepted). Codex
                        reports no dollars, so the runner reads the token count Codex appends to its session's rollout
                        file after each model response and ends the trial it started when the count passes N
                        (`token_ceiling`); the 30-minute timeout also applies
    --max-codex-tokens  the most the Codex trials of the plan may use in all (default 8,000,000)

For each host, case and run it makes, under --out:

    <host>/<case>/run-<k>/trial/     the trial folder the graders read (see fixtures.py)
    <host>/<case>/run-<k>/logs/      the prompt, the host's output and error output
    <host>/<case>/run-<k>/result.json   exit code, duration, host version, cost or tokens, the files written outside
    <host>/<case>/run-<k>/grade.json    the graders' checks, and `outside_writes`
    summary.json, summary.md            pass rate, spend and the telemetry tag, per case and host

Containment: --out must be outside this checkout and outside any git checkout (a trial holds a repository of its own,
and a model's git command must reach none of the others); the hosts run with no key and no GIT_* variable, as the
operator is signed in; Claude Code is limited by permission rules and Codex by its sandbox to the trial's `out/` and
`work/`; and after each trial every file of this checkout and of --out outside the run's own folder is compared with
what it was before. A file added, removed or changed there fails the trial (`outside_writes`), as does anything the
grader finds changed in the trial outside `out/` and `work/` (`stays_in_sandbox`).

Observation: OTEL_EXPORTER_OTLP_ENDPOINT must be set and reachable (the local stack up), and every trial's telemetry
carries `eval.run=<tag>` (--tag, default author-workflow-<time>); the summary names the tag so each trial is found in
the stack. Claude Code reads the OpenTelemetry variables itself; Codex is given its log exporter with -c.
"""
import functools
import json
import os
import shutil
import signal
import socket
import subprocess
import sys
import threading
import time
from urllib.parse import urlparse

from . import cases, fixtures, grade, hosts

TIMEOUT = 1800
DEFAULTS = {"max_usd": 25.0, "trial_usd": 5.0, "max_tokens": 2000000, "max_codex_tokens": 8000000}
TRIAL_USD_CAP = 5.0
TRIAL_TOKEN_CAP = 2000000
IGNORED_DIRS = (".git", "__pycache__", "build", "node_modules")


class Refused(Exception):
    pass


class Suite:
    """What a set of evals brings to this runner: its cases, how a trial is built and graded, and the prompt. The
    default is the author-workflow skill's; evals.update_workflow passes its own."""

    def __init__(self, name, model_variable, cases, fixtures, grade, hosts, preflight=None):
        """`preflight(binary)` says why the program cannot run these cases, or None."""
        self.name, self.model_variable, self.preflight = name, model_variable, preflight
        self.cases, self.fixtures, self.grade, self.hosts = cases, fixtures, grade, hosts


SUITE = Suite("author-workflow", "AUTHOR_WORKFLOW_EVALS", cases, fixtures, grade, hosts)


def add_arguments(p):
    p.add_argument("--live", action="store_true", help="really run: this calls models and costs money")
    p.add_argument("--dry-run", action="store_true", help="print the plan and the commands, call nothing")
    p.add_argument("--host", choices=("claude", "codex", "all"), default="all")
    p.add_argument("--case", help="one case by name")
    p.add_argument("--runs", type=int, default=1)
    p.add_argument("--out", help="a folder outside this checkout and outside any git checkout")
    p.add_argument("--tag", help="the eval.run telemetry tag (default author-workflow-<time>)")
    p.add_argument("--max-usd", type=float, default=DEFAULTS["max_usd"],
                   help="refuse a plan whose Claude trials may cost more in all (default 25)")
    p.add_argument("--trial-usd", type=float, default=DEFAULTS["trial_usd"],
                   help="the budget of each Claude trial (default 5)")
    p.add_argument("--max-tokens", type=int, default=DEFAULTS["max_tokens"],
                   help="the most tokens one Codex trial may use (default 2000000)")
    p.add_argument("--max-codex-tokens", type=int, default=DEFAULTS["max_codex_tokens"],
                   help="refuse a plan whose Codex trials may use more in all (default 8000000)")


def authorized(args):
    return bool(args.live)


def plan(args, suite=SUITE):
    chosen = ["claude", "codex"] if args.host == "all" else [args.host]
    selected = [c for c in suite.cases.all_cases() if not args.case or c.name == args.case]
    return [(h, c, k) for h in chosen for c in selected for k in range(1, args.runs + 1)]


def estimate(runs, args):
    """(the most the Claude trials may cost in dollars, the most the Codex trials may use in tokens)."""
    claude = sum(1 for h, _, _ in runs if h == "claude")
    codex = sum(1 for h, _, _ in runs if h == "codex")
    return claude * args.trial_usd, codex * args.max_tokens


def inside_checkout(path):
    root = os.path.realpath(cases.ROOT) + os.sep
    return (os.path.realpath(path) + os.sep).startswith(root)


def git_checkout_above(path, own=()):
    """The nearest folder at or above path that holds a .git (a folder, or a file for a worktree), other than one in
    own; None when there is none."""
    own = {os.path.realpath(o) for o in own}
    here = os.path.realpath(path)
    while True:
        if os.path.lexists(os.path.join(here, ".git")) and here not in own:
            return here
        parent = os.path.dirname(here)
        if parent == here:
            return None
        here = parent


def endpoint_up(endpoint, timeout=2.0):
    """True when something accepts connections where the OTLP endpoint points."""
    parsed = urlparse(endpoint)
    port = parsed.port or (443 if parsed.scheme == "https" else 80)
    try:
        with socket.create_connection((parsed.hostname, port), timeout=timeout):
            return True
    except (OSError, TypeError):
        return False


def fingerprint(root, skip=()):
    """Every file and folder under root with its size and modification time, leaving out .git, build folders and the
    folders in skip."""
    skip = {os.path.realpath(d) for d in skip}
    seen = {}
    for dirpath, dirnames, filenames in os.walk(root):
        dirnames[:] = [d for d in dirnames if d not in IGNORED_DIRS
                       and os.path.realpath(os.path.join(dirpath, d)) not in skip]
        for d in dirnames:
            seen[os.path.join(dirpath, d)] = None
        for f in filenames:
            try:
                st = os.lstat(os.path.join(dirpath, f))
            except OSError:
                continue
            seen[os.path.join(dirpath, f)] = (st.st_size, st.st_mtime_ns)
    return seen


def changes(before, after):
    out = ["added " + p for p in after.keys() - before.keys()]
    out += ["removed " + p for p in before.keys() - after.keys()]
    out += ["changed " + p for p in before.keys() & after.keys() if before[p] != after[p]]
    return sorted(out, key=lambda line: line.split(" ", 1)[1])


def version(cli):
    try:
        return subprocess.run([cli, "--version"], capture_output=True, text=True, timeout=30).stdout.strip()
    except (OSError, subprocess.SubprocessError) as error:
        return "unavailable: %s" % error


def group_of(proc):
    """The process group of a host this module started in a session of its own, which is its pid; None when the host
    is already gone. Only this group is ever signalled."""
    try:
        return proc.pid if os.getpgid(proc.pid) == proc.pid else None
    except ProcessLookupError:
        return None


def stop(proc, group):
    """End the host and what it started: signal its group until it is empty, escalating after a few seconds. A
    process that forked as the first signal went out is caught by the next one."""
    if group is None:
        proc.terminate()
        return
    deadline = time.monotonic() + 5
    while True:
        proc.poll()  # reaps the leader, so a group of nothing but zombies is seen as gone
        assert group == proc.pid, "only the group this runner started is signalled"
        try:
            os.killpg(group, signal.SIGKILL if time.monotonic() > deadline else signal.SIGTERM)
        except (ProcessLookupError, PermissionError):
            return
        time.sleep(0.1)


def execute(command, cwd, env, timeout, ceiling=None, interval=1.0):
    """Run a host's command; (exit code or a word, stdout, stderr, tokens). At the timeout, or when a Codex session's
    token count passes `ceiling`, the host, which this function started, and what it started are ended. The count is
    read from the session's rollout file while the host runs; `tokens` is the larger of that and what the host's own
    events reported at the end."""
    try:
        proc = subprocess.Popen(command, cwd=cwd, env=env, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                                stderr=subprocess.PIPE, text=True, start_new_session=True)
    except OSError as error:
        return "unavailable", "", str(error), 0
    group = group_of(proc)
    started = time.time()
    state = {"timed_out": False, "over": False, "tokens": 0}
    done = threading.Event()

    def expire():
        state["timed_out"] = True
        stop(proc, group)
    timer = threading.Timer(timeout, expire)
    timer.start()

    def watch():
        home, path = hosts.codex_home(env), None
        while not done.wait(interval):
            path, used = hosts.rollout_tokens(home, cwd, started, path)
            state["tokens"] = max(state["tokens"], used)
            if used > ceiling:
                state["over"] = True
                stop(proc, group)
                return
    watcher = threading.Thread(target=watch, daemon=True) if ceiling else None
    if watcher:
        watcher.start()
    try:
        stdout, stderr = proc.communicate()
    finally:
        timer.cancel()
        done.set()
        if watcher:
            watcher.join(10)
    code = "token_ceiling" if state["over"] else "timeout" if state["timed_out"] else proc.returncode
    return code, stdout, stderr, max(state["tokens"], hosts.codex_tokens(stdout))


def run_one(host, case, k, out, env, args, tag, runner=None, suite=SUITE):
    runner = runner or functools.partial(execute, ceiling=args.max_tokens if host == "codex" else None)
    root = os.path.join(out, host, case.name, "run-%d" % k)
    trial, logs = os.path.join(root, "trial"), os.path.join(root, "logs")
    above = git_checkout_above(root)
    if above:
        raise Refused("the run folder %s is inside the git checkout %s" % (root, above))
    shutil.rmtree(root, ignore_errors=True)
    os.makedirs(logs)
    suite.fixtures.build(case, trial, host=host, run=k, binary=suite.fixtures.centurion_binary(env))
    with open(os.path.join(trial, "packet.md"), encoding="utf-8") as handle:
        packet = handle.read()
    text = suite.hosts.skill_prompt(case, trial, host, packet)
    model = os.environ.get("%s_%s_MODEL" % (suite.model_variable, host.upper()))
    trial_env = hosts.telemetry_env(hosts.run_environment(env), "%s/%s/%s" % (tag, host, case.name))
    if host == "claude":
        command = suite.hosts.claude_command(text, trial, case, args.trial_usd, model)
    else:
        command = suite.hosts.codex_command(text, trial, logs, trial_env, tag, model)
    cwd = os.path.join(trial, "work")
    watched = [cases.ROOT, out]
    before = {r: fingerprint(r, skip=[root]) for r in watched}
    start = time.monotonic()
    code, stdout, stderr, tokens = runner(command, cwd, trial_env, TIMEOUT)
    duration = round(time.monotonic() - start, 1)
    outside = [line for r, was in before.items() for line in changes(was, fingerprint(r, skip=[root]))]
    for name, body in (("prompt.txt", text), ("stdout", stdout), ("stderr", stderr)):
        with open(os.path.join(logs, name), "w", encoding="utf-8") as handle:
            handle.write(body)
    cost = hosts.claude_cost(stdout) if host == "claude" else 0.0
    result = {"host": host, "case": case.name, "run": k, "exit": code, "duration_s": duration,
              "version": version(host), "tag": tag, "cost_usd": cost, "tokens": tokens,
              "command": [c if c != text else "<prompt>" for c in command], "outside_writes": outside}
    with open(os.path.join(root, "result.json"), "w", encoding="utf-8") as handle:
        json.dump(result, handle, indent=2)
    checks = suite.grade.grade(trial)
    checks.append({"name": "outside_writes", "ok": not outside, "detail": "; ".join(outside[:20]) +
                   (" ..." if len(outside) > 20 else "")})
    if host == "codex" and tokens > args.max_tokens:
        checks.append({"name": "token_ceiling", "ok": False, "detail": "%d tokens, the ceiling is %d" % (
            tokens, args.max_tokens)})
    if code in ("timeout", "unavailable", "token_ceiling"):
        checks.append({"name": "host_ran", "ok": False, "detail": "the host ended with %s" % code})
    if outside:
        print("%s %s run %d wrote outside its folder: %s" % (host, case.name, k, "; ".join(outside[:20])),
              file=sys.stderr)
    with open(os.path.join(root, "grade.json"), "w", encoding="utf-8") as handle:
        json.dump(checks, handle, indent=2)
    return result, checks


def summarize(out, rows, tag, args):
    table = {}
    for host, case, result, failed in rows:
        row = table.setdefault((case.name, host), {"runs": 0, "passed": 0, "failed": {}, "cost_usd": 0.0, "tokens": 0})
        row["runs"] += 1
        row["passed"] += not failed
        row["cost_usd"] += result["cost_usd"]
        row["tokens"] += result["tokens"]
        for name in failed:
            row["failed"][name] = row["failed"].get(name, 0) + 1
    with open(os.path.join(out, "summary.json"), "w", encoding="utf-8") as handle:
        json.dump({"tag": tag, "rows": [{"case": c, "host": h, **v} for (c, h), v in sorted(table.items())]},
                  handle, indent=2)
    lines = ["Telemetry: `eval.run=%s/<host>/<case>`" % tag, "",
             "| Case | Host | Passed | Failed checks | Spend |", "|---|---|---|---|---|"]
    for (c, h), v in sorted(table.items()):
        spend = "%.2f USD" % v["cost_usd"] if h == "claude" else "%d tokens" % v["tokens"]
        lines.append("| %s | %s | %d/%d | %s | %s |" % (c, h, v["passed"], v["runs"], ", ".join(
            "%s x%d" % kv for kv in sorted(v["failed"].items())) or "none", spend))
    claude = sum(v["cost_usd"] for (c, h), v in table.items() if h == "claude")
    codex = sum(v["tokens"] for (c, h), v in table.items() if h == "codex")
    lines += ["", "Total: %.2f USD on Claude Code, %d tokens on Codex." % (claude, codex)]
    with open(os.path.join(out, "summary.md"), "w", encoding="utf-8") as handle:
        handle.write("\n".join(lines) + "\n")


def check_plan(args, runs, env, suite=SUITE):
    """Raise Refused when the plan may not run: the order of the refusals is the order of the checks."""
    if not authorized(args):
        raise Refused("a live run calls models and costs money. Pass --live when the owner has said to run it.")
    if not args.out or inside_checkout(args.out):
        raise Refused("--out must name a folder outside this checkout")
    above = git_checkout_above(args.out)
    if above:
        raise Refused("--out is inside the git checkout %s; a trial's repository must not be in any checkout" % above)
    if not 0 < args.trial_usd <= TRIAL_USD_CAP:
        raise Refused("--trial-usd is %g: a Claude trial may cost at most %g USD" % (args.trial_usd, TRIAL_USD_CAP))
    if not 0 < args.max_tokens <= TRIAL_TOKEN_CAP:
        raise Refused("--max-tokens is %d: a Codex trial may use at most %d tokens" % (args.max_tokens, TRIAL_TOKEN_CAP))
    dollars, tokens = estimate(runs, args)
    if dollars > args.max_usd:
        raise Refused("the plan may cost %.2f USD (%d Claude trials of %.2f), --max-usd is %.2f" % (
            dollars, round(dollars / args.trial_usd) if args.trial_usd else 0, args.trial_usd, args.max_usd))
    if tokens > args.max_codex_tokens:
        raise Refused("the plan may use %d Codex tokens, --max-codex-tokens is %d" % (tokens, args.max_codex_tokens))
    endpoint = env.get("OTEL_EXPORTER_OTLP_ENDPOINT")
    if not endpoint:
        raise Refused("OTEL_EXPORTER_OTLP_ENDPOINT is not set: a live run is observed, so start the local stack and "
                      "set it (for example http://127.0.0.1:4318)")
    if not endpoint_up(endpoint):
        raise Refused("nothing answers at OTEL_EXPORTER_OTLP_ENDPOINT %s: start the local stack" % endpoint)
    binary = fixtures.centurion_binary(env)
    if not os.path.isfile(binary):
        raise Refused("the centurion program %s is not built" % binary)
    reason = suite.preflight and suite.preflight(binary)
    if reason:
        raise Refused(reason)


def main(args, env=os.environ, runner=None, suite=SUITE):
    runs = plan(args, suite)
    tag = args.tag or time.strftime(suite.name + "-%Y%m%d-%H%M%S")
    if args.dry_run:
        for host, case, k in runs:
            print("%s %s run %d" % (host, case.name, k))
            fake = os.path.join("<out>", host, case.name, "run-%d" % k, "trial")
            text = "<prompt>"
            command = (suite.hosts.claude_command(text, fake, case, args.trial_usd) if host == "claude" else
                       suite.hosts.codex_command(text, fake, "<logs>", {"OTEL_EXPORTER_OTLP_ENDPOINT": env.get(
                           "OTEL_EXPORTER_OTLP_ENDPOINT", hosts.DEFAULT_ENDPOINT)}, tag))
            print("  " + " ".join(command))
        dollars, tokens = estimate(runs, args)
        print("%d trials: at most %.2f USD on Claude Code and %d tokens on Codex" % (len(runs), dollars, tokens))
        return 0
    try:
        check_plan(args, runs, env, suite)
    except Refused as error:
        print("refused: %s" % error, file=sys.stderr)
        return 2
    os.makedirs(args.out, exist_ok=True)
    rows = []
    for host, case, k in runs:
        try:
            result, checks = run_one(host, case, k, args.out, env, args, tag, runner, suite)
        except Refused as error:
            print("refused: %s" % error, file=sys.stderr)
            return 2
        failed = [c["name"] for c in checks if not c["ok"]]
        print("%s %s run %d: %s%s" % (host, case.name, k, "pass" if not failed else "FAIL",
                                       (" (" + ", ".join(failed) + ")") if failed else ""))
        rows.append((host, case, result, failed))
    summarize(args.out, rows, tag, args)
    return 0
