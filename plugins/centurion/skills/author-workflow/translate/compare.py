#!/usr/bin/env python3
"""Compare a Claude Code workflow run with the run of its translation, by structure and by end state.

The live comparison check of the translator: three scripts of the three shapes a translation must keep (a fan-out of a
helper, then a build and a verify call; a pipeline; and a sequential plan, build, verify and fix loop) run against
copies of one fixture repository, once in Claude Code and once through `js2lua.py --run`, and each pair gets a verdict.
The fixture is tic-tac-toe for the terminal in C: a specification, a header, stubbed source files and a test that
`make test` builds with `cc` and runs, failing until an agent writes the functions. The verdicts:

- `match`: the same phases in the same order, the same number of agent calls and null items, a returned value of the
  same shape, the same files changed and the same test result;
- `data_dependent`: the structure is the same but what the models' answers decide differs: the number of calls or of
  null items, the rounds of a loop, a phase only one side entered (in an order both keep), or the same test result
  reached by changing other files;
- `differs`: the order of the phases, the shape of the returned value, the run's status or the test result differ.

Commands, run in this order for each pair:

    compare.py prepare DIR                  copy the fixture repository twice per pair, as git repositories
    compare.py centurion DIR PAIR [...]     run the translation of PAIR's script with --run, under the ceilings
    compare.py compare DIR PAIR --claude-record wf_ID.json [--claude-usd USD]
    compare.py summary DIR

The Claude Code side is run by hand in Claude Code: `prepare` prints, per pair, the directory to start Claude Code
in, the script and the arguments to run it with. `--claude-record` is the run record Claude Code writes beside its
scripts (`workflows/wf_<id>.json`). The Centurion side's agents work in the run's own worktree of the pair's other
copy, and its end state is read there.

Spending: a pair may spend 10 USD on both sides together and the comparison 100 USD in all, retries included. The Centurion side's run
cost ceiling is what the pair and the total have left, so `centurion` refuses to start when either has nothing left; a
Claude Code side whose cost is not given with `--claude-usd` counts as the pair's whole ceiling. The state file
(`DIR/compare-state.json`) records run ids, statuses, counts and amounts only: no prompt, answer or file content.

Standard library only. This script calls no model itself; `centurion` starts a run that does.
"""

from __future__ import annotations

import argparse
import fcntl
import json
import math
import os
import re
import shutil
import subprocess
import sys
from contextlib import contextmanager
from pathlib import Path

HERE = Path(__file__).resolve().parent
FIXTURE_REPOSITORY = HERE / "compare" / "repo"
SCRIPTS = HERE / "compare" / "scripts"
# The pairs, in the order they are run, and their scripts.
PAIRS = {
    "fan-out-verify": "fan-out-verify.js",
    "pipeline": "pipeline.js",
    "plan-build-fix": "plan-build-fix.js",
}
# The fixture's source files, one item each in the scripts' fan-out and pipeline.
UNITS = ["board", "rules", "render", "computer"]
PAIR_CEILING_USD = 10.0
TOTAL_CEILING_USD = 100.0
# The commands the agents may run, as `--command-prefix` gives them: the tests, the game, and the compiler alone.
COMMAND_PREFIXES = ["make test", "make ttt", "cc"]
TEST_COMMAND = ["make", "-s", "test"]
# Run first, so the test result is of a fresh build and never of objects an earlier build left.
CLEAN_COMMAND = ["make", "-s", "clean"]
STATE = "compare-state.json"
VERDICTS = ("match", "data_dependent", "differs")


# --- state -----------------------------------------------------------------------------------------------------------

def load_state(directory: Path) -> dict:
    path = directory / STATE
    if not path.exists():
        raise SystemExit(f"error: {directory} is not prepared: run compare.py prepare {directory}")
    return json.loads(path.read_text(encoding="utf-8"))


def save_state(directory: Path, state: dict) -> None:
    """Writes the state whole: to a file beside it, then renamed over it, so a reader never sees half of it."""
    path = directory / STATE
    temporary = path.with_name(path.name + ".new")
    temporary.write_text(json.dumps(state, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    os.replace(temporary, path)


@contextmanager
def locked_state(directory: Path):
    """The state, read under an exclusive lock on `DIR/compare-state.json.lock` and written back when the block ends
    without an error, so two commands on one directory never lose each other's update. Hold it for a read, a change and
    a write only: never across a run."""
    with open(directory / (STATE + ".lock"), "a", encoding="utf-8") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        try:
            state = load_state(directory)
            yield state
            save_state(directory, state)
        finally:
            fcntl.flock(lock, fcntl.LOCK_UN)


def pair_spent(record: dict) -> float:
    """What a pair has spent: the Centurion side's recorded cost, and the Claude Code side's, or the pair's whole
    ceiling once that side has run without a cost given."""
    spent = record.get("centurion", {}).get("cost_usd", 0.0)
    claude = record.get("claude")
    if claude is not None:
        spent += claude["cost_usd"] if claude.get("cost_usd") is not None else PAIR_CEILING_USD
    return spent


def total_spent(state: dict) -> float:
    return sum(pair_spent(record) for record in state["pairs"].values())


def ceiling_left(state: dict, pair: str) -> float:
    """The most the Centurion side of `pair` may spend: what the pair and the comparison have left."""
    return max(0.0, min(PAIR_CEILING_USD - pair_spent(state["pairs"][pair]), TOTAL_CEILING_USD - total_spent(state)))


# --- prepare ---------------------------------------------------------------------------------------------------------

def git(repo: Path, *words: str) -> subprocess.CompletedProcess:
    return subprocess.run(["git", "-C", str(repo), *words], capture_output=True, text=True, check=False)


def init_repository(target: Path) -> str:
    """A copy of the fixture repository at `target`, committed; returns the commit."""
    shutil.copytree(FIXTURE_REPOSITORY, target, ignore=shutil.ignore_patterns("build"))
    for words in (("init", "-q"), ("add", "-A"),
                  ("-c", "user.name=compare", "-c", "user.email=compare@localhost", "commit", "-q", "-m", "fixture")):
        done = git(target, *words)
        if done.returncode != 0:
            raise SystemExit(f"error: git {words[0]} in {target} failed: {done.stderr.strip()}")
    return git(target, "rev-parse", "HEAD").stdout.strip()


def script_args() -> dict:
    """The scripts' `args`. Their agents work in the current directory: Claude Code's session's, and the Centurion
    run's worktree."""
    return {"units": UNITS}


def prepare(directory: Path) -> int:
    if directory.exists() and any(directory.iterdir()):
        print(f"error: {directory} is not empty")
        return 1
    directory.mkdir(parents=True, exist_ok=True)
    directory = directory.resolve()
    state = {"pairs": {}, "pair_ceiling_usd": PAIR_CEILING_USD, "total_ceiling_usd": TOTAL_CEILING_USD}
    for pair, script in PAIRS.items():
        record = {"script": script}
        for side in ("claude", "centurion"):
            repo = directory / pair / side
            record[f"{side}_repo"] = str(repo)
            record[f"{side}_base"] = init_repository(repo)
        state["pairs"][pair] = record
        print(f"{pair}: start Claude Code in {record['claude_repo']} and run {SCRIPTS / script} "
              f"with args {json.dumps(script_args())}")
    save_state(directory, state)
    print(f"ceilings: {PAIR_CEILING_USD:g} USD a pair, {TOTAL_CEILING_USD:g} USD in all")
    return 0


# --- the Centurion side ----------------------------------------------------------------------------------------------

def parse_run_output(text: str) -> dict:
    """The run id, status and outcome `js2lua.py --run` printed."""
    run_id = next((line.split()[1] for line in text.splitlines() if line.startswith("run: ")), None)
    status, outcome = None, None
    lines = text.splitlines()
    for index, line in enumerate(lines):
        words = line.split()
        if run_id and len(words) >= 2 and words[0] == run_id:
            status = words[1]
            if index + 1 < len(lines):
                match = re.match(r"\s+(result|error):\s+(.*)$", lines[index + 1])
                if match:
                    try:
                        outcome = json.loads(match.group(2))
                    except ValueError:
                        outcome = None
    return {"run_id": run_id, "status": status, "outcome": outcome}


def centurion_side(directory: Path, pair: str, args) -> int:
    # Under the lock: the check, and the share of the ceiling this side may spend, held in the file as its cost while
    # the run goes on, so a side of another pair started meanwhile sees it spent.
    with locked_state(directory) as state:
        if pair not in state["pairs"]:
            print(f"error: no pair {pair}: one of {', '.join(PAIRS)}")
            return 1
        record = state["pairs"][pair]
        if "centurion" in record:
            print(f"error: the Centurion side of {pair} has run or is running: {record['centurion'].get('run_id')}")
            return 1
        ceiling = math.floor(ceiling_left(state, pair) * 100) / 100
        if ceiling < 0.01:
            print(f"error: {pair} has no money left under the ceilings (spent {total_spent(state):.2f} USD in all)")
            return 1
        record["centurion"] = {"run_id": None, "status": "running", "cost_usd": ceiling}
        repo = Path(record["centurion_repo"])
        script = record["script"]
    command = [sys.executable, str(HERE / "js2lua.py"), str(SCRIPTS / script), "--run",
               "--repository", str(repo), "--max-run-usd", f"{ceiling:.2f}",
               "--input", json.dumps(script_args()), "--version", str(args.version)]
    for prefix in COMMAND_PREFIXES:
        command += ["--command-prefix", prefix]
    for flag, value in (("--centurion", args.centurion), ("--database", args.database)):
        if value is not None:
            command += [flag, str(value)]
    if args.local:
        command.append("--local")
    print(f"{pair}: centurion side under a run cost ceiling of {ceiling:.2f} USD")
    sys.stdout.flush()
    done = subprocess.run(command, capture_output=True, text=True, check=False)
    print(done.stdout.rstrip())
    run = parse_run_output(done.stdout)
    if run["run_id"] is None:
        with locked_state(directory) as state:
            # Nothing ran: the held share goes back.
            del state["pairs"][pair]["centurion"]
        print(f"error: the run did not start (exit {done.returncode})")
        return 1
    metrics = centurion_metrics(args, run["run_id"])
    outcome = run["outcome"] or {}
    side = {
        "run_id": run["run_id"], "status": run["status"], "cost_usd": metrics.get("cost_usd", 0.0),
        "calls": metrics.get("calls"), "phases": phases_of_logs(outcome.get("logs")),
        "result": outcome.get("result"), "error_code": outcome.get("code"),
        "worktree": run_worktree(repo, run["run_id"]),
    }
    with locked_state(directory) as state:
        state["pairs"][pair]["centurion"] = side
    print(f"{pair}: {run['status']}, {side['calls']} calls, {side['cost_usd']:.4f} USD")
    return 0


def run_worktree(repo: Path, run_id: str) -> str | None:
    """The root run's worktree of `repo`, where its agents worked: the git worktree named after the run."""
    for line in git(repo, "worktree", "list", "--porcelain").stdout.splitlines():
        if line.startswith("worktree ") and Path(line[len("worktree "):]).name == run_id:
            return line[len("worktree "):]
    return None


def centurion_metrics(args, run_id: str) -> dict:
    """The run tree's calls and cost from `centurion run metrics`; nothing when it cannot be read."""
    binary = args.centurion or os.environ.get("CENTURION_BIN") or shutil.which("centurion") or "centurion"
    command = [str(binary)] + (["--database", str(args.database)] if args.database else [])
    command += (["--daemon", "never"] if args.local else []) + ["run", "metrics", run_id, "--json"]
    try:
        done = subprocess.run(command, capture_output=True, text=True, check=False)
        total = json.loads(done.stdout)["total"]
    except (OSError, ValueError, KeyError):
        return {}
    return {"calls": total.get("calls"), "cost_usd": total.get("cost_usd", 0.0)}


def phases_of_logs(logs) -> list:
    """The parent run's phases, in order, from its log: a child run's phase is its own."""
    if not isinstance(logs, list):
        return []
    return [line[len("phase: "):] for line in logs if isinstance(line, str) and line.startswith("phase: ")]


# --- the Claude Code side --------------------------------------------------------------------------------------------

def read_claude_record(path: Path) -> dict:
    """Phases, calls, status and result of a Claude Code run record."""
    record = json.loads(path.read_text(encoding="utf-8"))
    progress = record.get("workflowProgress") or []
    phases = [entry.get("title") for entry in progress if entry.get("type") == "workflow_phase"]
    agents = [entry for entry in progress if entry.get("type") == "workflow_agent"]
    calls = record.get("agentCount", len(agents))
    return {"run_id": record.get("runId"), "status": record.get("status"), "phases": phases, "calls": calls,
            "result": record.get("result")}


# --- comparison ------------------------------------------------------------------------------------------------------

def shape(value):
    """The type skeleton of a JSON value: an object's keys and their shapes, a list's element shapes without nulls."""
    if isinstance(value, dict):
        return {key: shape(item) for key, item in sorted(value.items())}
    if isinstance(value, list):
        shapes = []
        for item in value:
            if item is not None and shape(item) not in shapes:
                shapes.append(shape(item))
        return ["list", shapes]
    if value is None:
        return "null"
    if isinstance(value, bool):
        return "boolean"
    if isinstance(value, (int, float)):
        return "number"
    return type(value).__name__ if not isinstance(value, str) else "string"


def nulls(value) -> int:
    """How many null items the lists of a JSON value hold."""
    if isinstance(value, dict):
        return sum(nulls(item) for item in value.values())
    if isinstance(value, list):
        return sum(1 if item is None else nulls(item) for item in value)
    return 0


def worse(*verdicts: str) -> str:
    return max(verdicts, key=VERDICTS.index)


def compare_structure(claude: dict, centurion: dict) -> tuple[str, list]:
    notes = []
    verdict = "match"
    if claude["status"] != centurion["status"]:
        notes.append(f"status: {claude['status']} and {centurion['status']}")
        verdict = "differs"
    claude_phases, centurion_phases = dedupe(claude["phases"]), dedupe(centurion["phases"])
    if claude_phases != centurion_phases:
        notes.append(f"phases: {claude_phases} and {centurion_phases}")
        # A phase one side never entered, in an order both keep, is a branch the answers decided (a fix round that
        # was not needed); any other difference is not.
        branch = subsequence(claude_phases, centurion_phases) or subsequence(centurion_phases, claude_phases)
        verdict = worse(verdict, "data_dependent" if branch else "differs")
    elif claude["phases"] != centurion["phases"]:
        notes.append(f"phase rounds: {len(claude['phases'])} and {len(centurion['phases'])}")
        verdict = worse(verdict, "data_dependent")
    if shape(claude["result"]) != shape(centurion["result"]):
        notes.append("returned value: different shapes")
        verdict = "differs"
    if claude["calls"] != centurion["calls"]:
        notes.append(f"agent calls: {claude['calls']} and {centurion['calls']}")
        verdict = worse(verdict, "data_dependent")
    if nulls(claude["result"]) != nulls(centurion["result"]):
        notes.append(f"null items: {nulls(claude['result'])} and {nulls(centurion['result'])}")
        verdict = worse(verdict, "data_dependent")
    return verdict, notes


def subsequence(short: list, long: list) -> bool:
    """Whether `short` is `long` with some items left out, in the same order."""
    rest = iter(long)
    return all(item in rest for item in short)


def dedupe(phases: list) -> list:
    """Phases with repeats collapsed: a loop that enters Fix and Verify again is one more round, not a new phase."""
    seen = []
    for phase in phases:
        if phase not in seen:
            seen.append(phase)
    return seen


def end_state(repo: Path, base: str) -> dict:
    """The files a run changed from the fixture commit, committed or not, and whether the tests pass."""
    changed = set(git(repo, "diff", "--name-only", base).stdout.split())
    changed |= {line[3:] for line in git(repo, "status", "--porcelain").stdout.splitlines() if line.startswith("??")}
    changed = sorted(changed)
    subprocess.run(CLEAN_COMMAND, cwd=repo, capture_output=True, text=True, check=False)
    tests = subprocess.run(TEST_COMMAND, cwd=repo, capture_output=True, text=True, check=False)
    return {"changed": changed, "tests_pass": tests.returncode == 0}


def compare_end_state(claude: dict, centurion: dict) -> tuple[str, list]:
    if claude["tests_pass"] != centurion["tests_pass"]:
        return "differs", [f"tests pass: {claude['tests_pass']} and {centurion['tests_pass']}"]
    if claude["changed"] != centurion["changed"]:
        return "data_dependent", [f"changed files: {claude['changed']} and {centurion['changed']}"]
    return "match", []


def compare(directory: Path, pair: str, args) -> int:
    with locked_state(directory) as state:
        return compare_locked(state, pair, args)


def compare_locked(state: dict, pair: str, args) -> int:
    record = state["pairs"].get(pair)
    if record is None or "centurion" not in record or record["centurion"].get("status") == "running":
        print(f"error: run the Centurion side of {pair} first")
        return 1
    if args.claude_usd is not None and args.claude_usd < 0:
        print("error: --claude-usd must be 0 or more")
        return 1
    claude = read_claude_record(args.claude_record)
    record["claude"] = {"run_id": claude["run_id"], "status": claude["status"], "calls": claude["calls"],
                        "phases": claude["phases"], "cost_usd": args.claude_usd}
    structure, structure_notes = compare_structure(claude, record["centurion"])
    claude_end = end_state(Path(record["claude_repo"]), record["claude_base"])
    centurion_end = end_state(Path(record["centurion"].get("worktree") or record["centurion_repo"]),
                              record["centurion_base"])
    ending, ending_notes = compare_end_state(claude_end, centurion_end)
    verdict = worse(structure, ending)
    record["verdict"] = {"verdict": verdict, "structure": structure, "end_state": ending,
                         "notes": structure_notes + ending_notes, "spent_usd": round(pair_spent(record), 4),
                         "over_pair_ceiling": pair_spent(record) > PAIR_CEILING_USD}
    print(f"{pair}: {verdict} (structure {structure}, end state {ending})")
    for note in structure_notes + ending_notes:
        print(f"  {note}")
    if record["verdict"]["over_pair_ceiling"]:
        print(f"  the pair spent {pair_spent(record):.2f} USD, past its ceiling of {PAIR_CEILING_USD:g}")
    return 0


def summary(directory: Path) -> int:
    state = load_state(directory)
    for pair, record in state["pairs"].items():
        verdict = record.get("verdict", {}).get("verdict", "not compared")
        print(f"{pair}: {verdict}, {pair_spent(record):.2f} USD")
    print(f"total: {total_spent(state):.2f} USD of {TOTAL_CEILING_USD:g}")
    return 0


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description="Compare a Claude Code workflow run with its translation's run.")
    commands = parser.add_subparsers(dest="command", required=True)
    commands.add_parser("prepare", help="copy the fixture repository twice per pair").add_argument("dir", type=Path)
    side = commands.add_parser("centurion", help="run the translation of a pair's script with js2lua.py --run")
    side.add_argument("dir", type=Path)
    side.add_argument("pair", choices=list(PAIRS))
    side.add_argument("--centurion", type=Path, help="the centurion binary (as js2lua.py --run)")
    side.add_argument("--database", type=Path)
    side.add_argument("--local", action="store_true")
    side.add_argument("--version", type=int, default=1, help="the bundle version to install (default 1)")
    both = commands.add_parser("compare", help="compare a pair's two runs")
    both.add_argument("dir", type=Path)
    both.add_argument("pair", choices=list(PAIRS))
    both.add_argument("--claude-record", type=Path, required=True, help="Claude Code's run record, wf_<id>.json")
    both.add_argument("--claude-usd", type=float, help="what the Claude Code run cost (default: the pair's ceiling)")
    commands.add_parser("summary", help="the verdicts and the spending").add_argument("dir", type=Path)
    args = parser.parse_args(argv)
    if args.command == "prepare":
        return prepare(args.dir)
    directory = args.dir.resolve()
    if args.command == "centurion":
        return centurion_side(directory, args.pair, args)
    if args.command == "compare":
        return compare(directory, args.pair, args)
    return summary(directory)


if __name__ == "__main__":
    sys.exit(main())
