#!/usr/bin/env python3
"""Tests of compare.py, the live comparison check, offline: no model is called. The run test drives the Centurion side
against the fake claude and is skipped without the built binary, unless CENTURION_REQUIRE_RUN=1."""

import io
import json
import os
import shutil
import subprocess
import sys
import unittest
from contextlib import redirect_stdout
from pathlib import Path
from tempfile import TemporaryDirectory

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))

import compare  # noqa: E402
import js2lua  # noqa: E402

REPO = HERE.parents[4]
FAKE_CLAUDE = REPO / "src" / "host" / "testdata" / "fake-claude"
CENTURION = Path(os.environ.get("CENTURION_BIN", REPO / "build" / "debug" / "bin" / "centurion"))
# A reference implementation of the fixture's functions, for the tests only: it is never copied into a fixture copy
# an agent sees.
SOLUTION = HERE / "compare" / "solution" / "src"
SOURCES = [f"src/{unit}.c" for unit in compare.UNITS]


def solve(repo):
    for source in SOLUTION.iterdir():
        (Path(repo) / "src" / source.name).write_text(source.read_text())


PREFIXES = [prefix.split() for prefix in compare.COMMAND_PREFIXES]


def quiet(function, *args):
    out = io.StringIO()
    with redirect_stdout(out):
        code = function(*args)
    return code, out.getvalue()


def claude_record(path, phases, calls, result, status="completed"):
    """A Claude Code run record with the fields compare.py reads."""
    progress = [{"type": "workflow_phase", "index": i + 1, "title": title} for i, title in enumerate(phases)]
    progress += [{"type": "workflow_agent", "index": i + 1} for i in range(calls)]
    path.write_text(json.dumps({"runId": "wf_test", "status": status, "agentCount": calls, "result": result,
                                "workflowProgress": progress}))
    return path


class ScriptsTest(unittest.TestCase):
    def test_the_three_scripts_translate_with_nothing_unsupported(self):
        for name in compare.PAIRS.values():
            result = js2lua.translate((compare.SCRIPTS / name).read_text(), None, 1, "/abs/repo",
                                      command_prefixes=PREFIXES)
            self.assertTrue(result["ok"], (name, result.get("problems")))
            # The scripts name every model and effort, and keep to the fixture: no default, no outside path.
            meaning = {change for change, _ in result["meaning_changes"]}
            self.assertFalse({"implicit_tools", "path_outside_repository", "prompt_needs_shell"} & meaning, name)
            self.assertFalse([change for change in meaning if change.startswith("default_")], name)

    def test_the_shapes_are_a_fan_out_a_pipeline_and_a_sequence(self):
        fan_out = js2lua.translate((compare.SCRIPTS / "fan-out-verify.js").read_text(), None, 1, "/abs/repo",
                                   command_prefixes=PREFIXES)
        self.assertEqual(list(fan_out["children"]), ["compare-fan-out-verify-fn-study"])
        pipeline = js2lua.translate((compare.SCRIPTS / "pipeline.js").read_text(), None, 1, "/abs/repo",
                                    command_prefixes=PREFIXES)
        self.assertEqual(list(pipeline["children"]), ["compare-pipeline-pipe-1"])
        sequence = js2lua.translate((compare.SCRIPTS / "plan-build-fix.js").read_text(), None, 1, "/abs/repo",
                                    command_prefixes=PREFIXES)
        self.assertEqual(sequence["children"], {})
        # The calls that build or check run commands under the granted prefixes, and only those.
        commands = json.loads(sequence["files"]["bundle.json"])["needs"][0]["limits"]["commands"]
        self.assertEqual(commands["claude"]["prefixes"], PREFIXES)

    def test_the_fixture_builds_and_fails_its_tests_until_its_functions_are_written(self):
        with TemporaryDirectory() as root:
            repo = Path(root) / "r"
            compare.init_repository(repo)
            stubs = subprocess.run(compare.TEST_COMMAND, cwd=repo, capture_output=True, text=True, check=False)
            self.assertNotEqual(stubs.returncode, 0)
            self.assertRegex(stubs.stdout, r"\d+ checks, \d+ failed")  # it built: the checks ran and failed
            self.assertFalse(compare.end_state(repo, "HEAD")["tests_pass"])
            solve(repo)
            self.assertEqual(compare.end_state(repo, "HEAD"), {"changed": sorted(SOURCES), "tests_pass": True})
            game = subprocess.run(["make", "-s", "ttt"], cwd=repo, capture_output=True, text=True, check=False)
            self.assertEqual(game.returncode, 0, game.stdout + game.stderr)
            played = subprocess.run([str(repo / "build" / "ttt")], input="1\n4\n1\n2\n5\n3\n", cwd=repo,
                                    capture_output=True, text=True, check=False)
            self.assertIn("Invalid move: that cell is taken", played.stdout)
            self.assertTrue(played.stdout.endswith("X wins\n"), played.stdout)
            computer = subprocess.run([str(repo / "build" / "ttt"), "--computer"], input="1\n2\n9\n", cwd=repo,
                                      capture_output=True, text=True, check=False)
            self.assertTrue(computer.stdout.endswith("O wins\n"), computer.stdout)


class StructureTest(unittest.TestCase):
    def side(self, phases, calls, result, status="completed"):
        return {"phases": phases, "calls": calls, "result": result, "status": status}

    def test_the_same_run_is_a_match(self):
        one = self.side(["Review", "Verify"], 4, {"faulty": ["mean"], "reviewed": 3})
        self.assertEqual(compare.compare_structure(one, dict(one)), ("match", []))

    def test_counts_the_answers_decide_are_data_dependent(self):
        claude = self.side(["Plan", "Build", "Verify"], 3, {"passed": True, "rounds": 0})
        again = self.side(["Plan", "Build", "Verify", "Fix", "Verify"], 5, {"passed": True, "rounds": 1})
        verdict, notes = compare.compare_structure(claude, again)
        self.assertEqual(verdict, "data_dependent")
        self.assertEqual(notes, ["phases: ['Plan', 'Build', 'Verify'] and ['Plan', 'Build', 'Verify', 'Fix']",
                                 "agent calls: 3 and 5"])
        rounds = compare.compare_structure(self.side(["P", "F", "V"], 3, {}), self.side(["P", "F", "V", "F", "V"], 5, {}))
        self.assertEqual(rounds, ("data_dependent", ["phase rounds: 3 and 5", "agent calls: 3 and 5"]))
        nulls = compare.compare_structure(self.side(["P"], 6, {"r": [1, None, 3]}), self.side(["P"], 6, {"r": [1, 2, 3]}))
        self.assertEqual(nulls[0], "data_dependent")

    def test_phases_shapes_and_statuses_that_differ(self):
        base = self.side(["Review", "Verify"], 4, {"faulty": ["mean"]})
        cases = (self.side(["Verify", "Review"], 4, {"faulty": ["mean"]}),
                 self.side(["Review", "Verify"], 4, {"faulty": "mean"}),
                 self.side(["Review", "Verify"], 4, {"faulty": ["mean"]}, status="failed"))
        for other in cases:
            self.assertEqual(compare.compare_structure(base, other)[0], "differs", other)

    def test_a_null_item_keeps_the_shape_of_its_list(self):
        self.assertEqual(compare.shape({"r": [{"a": 1}, None]}), compare.shape({"r": [{"a": 2}]}))
        self.assertEqual(compare.nulls({"r": [None, {"x": [None]}]}), 2)


class EndStateTest(unittest.TestCase):
    def test_the_test_result_decides_and_other_files_are_data_dependent(self):
        with TemporaryDirectory() as root:
            one, two = Path(root) / "one", Path(root) / "two"
            base_one, base_two = compare.init_repository(one), compare.init_repository(two)
            solve(one)
            solve(two)
            first, second = compare.end_state(one, base_one), compare.end_state(two, base_two)
            self.assertEqual(first, {"changed": sorted(SOURCES), "tests_pass": True})
            self.assertEqual(compare.compare_end_state(first, second), ("match", []))
            (two / "NOTES.md").write_text("fixed\n")
            self.assertEqual(compare.compare_end_state(first, compare.end_state(two, base_two))[0], "data_dependent")
            subprocess.run(["git", "-C", str(two), "checkout", "-q", "--", "src/rules.c"], check=True)
            self.assertEqual(compare.compare_end_state(first, compare.end_state(two, base_two))[0], "differs")


class CeilingTest(unittest.TestCase):
    def state(self, pairs):
        return {"pairs": pairs}

    def test_a_claude_side_without_a_cost_counts_the_whole_pair(self):
        state = self.state({"pipeline": {"claude": {"cost_usd": None}}, "plan-build-fix": {}})
        self.assertEqual(compare.ceiling_left(state, "pipeline"), 0)
        self.assertEqual(compare.ceiling_left(state, "plan-build-fix"), 10)

    def test_the_total_ceiling_caps_the_last_pair(self):
        # The first pair went past its own ceiling on the Claude Code side, which compare.py cannot stop.
        state = self.state({"a": {"claude": {"cost_usd": 50.0}, "centurion": {"cost_usd": 1.0}},
                            "b": {"claude": {"cost_usd": 40.0}, "centurion": {"cost_usd": 0.5}},
                            "c": {"claude": {"cost_usd": 0.5}}})
        self.assertEqual(compare.TOTAL_CEILING_USD, 100)
        self.assertAlmostEqual(compare.ceiling_left(state, "c"), 100 - 92)
        state["pairs"]["c"]["claude"]["cost_usd"] = 3.0
        self.assertAlmostEqual(compare.ceiling_left(state, "c"), 100 - 94.5)

    def test_the_centurion_side_refuses_with_nothing_left(self):
        with TemporaryDirectory() as root:
            directory = Path(root) / "d"
            self.assertEqual(quiet(compare.prepare, directory)[0], 0)
            state = compare.load_state(directory)
            for pair in ("fan-out-verify", "plan-build-fix"):
                state["pairs"][pair]["claude"] = {"cost_usd": None}
                state["pairs"][pair]["centurion"] = {"cost_usd": 4.0}
            state["pairs"]["pipeline"]["claude"] = {"cost_usd": 9.995}
            compare.save_state(directory, state)
            code, out = quiet(compare.main, ["centurion", str(directory), "pipeline",
                                             "--centurion", str(Path(root) / "none")])
            self.assertEqual(code, 1)
            self.assertIn("no money left", out)


class StateLockTest(unittest.TestCase):
    """Two commands on one directory never lose each other's update: each reads, changes and writes the state file
    under a lock, and a Centurion side holds its share of the ceiling in the file while its run goes on."""

    def test_concurrent_updates_all_land(self):
        with TemporaryDirectory() as root:
            directory = Path(root) / "d"
            quiet(compare.prepare, directory)
            script = ("import sys, time\nsys.path.insert(0, sys.argv[1])\nimport compare\nfrom pathlib import Path\n"
                      "with compare.locked_state(Path(sys.argv[2])) as state:\n"
                      "    seen = state.setdefault('seen', [])\n    time.sleep(0.05)\n    seen.append(sys.argv[3])\n")
            workers = [subprocess.Popen([sys.executable, "-c", script, str(HERE), str(directory), str(index)])
                       for index in range(8)]
            for worker in workers:
                self.assertEqual(worker.wait(), 0)
            self.assertEqual(sorted(compare.load_state(directory)["seen"]), [str(index) for index in range(8)])

    def test_a_centurion_side_keeps_what_another_command_wrote_while_it_ran(self):
        with TemporaryDirectory() as root:
            directory = Path(root) / "d"
            quiet(compare.prepare, directory)
            seen = {}

            def run(command, **kwargs):
                if "--run" not in command:  # the metrics read and git: nothing to read here
                    return subprocess.CompletedProcess(command, 1, stdout="", stderr="")
                # While this side runs, its share is held in the file, and another command records a pair of its own.
                held = compare.load_state(directory)["pairs"]["pipeline"]["centurion"]
                seen["held"] = (held["status"], held["cost_usd"])
                with compare.locked_state(directory) as state:
                    state["pairs"]["plan-build-fix"]["claude"] = {"run_id": "other", "cost_usd": 1.0}
                return subprocess.CompletedProcess(command, 0, stdout="run: r-1\nr-1  completed  x\n"
                                                   '  result: {"result":{"units":4},"logs":[]}\n', stderr="")

            original = compare.subprocess.run
            compare.subprocess.run = run
            try:
                code, out = quiet(compare.main, ["centurion", str(directory), "pipeline", "--centurion",
                                                 str(Path(root) / "none")])
            finally:
                compare.subprocess.run = original
            self.assertEqual(code, 0, out)
            self.assertEqual(seen["held"], ("running", 10.0))
            pairs = compare.load_state(directory)["pairs"]
            self.assertEqual(pairs["plan-build-fix"]["claude"]["run_id"], "other")
            self.assertEqual(pairs["pipeline"]["centurion"]["run_id"], "r-1")
            self.assertEqual(pairs["pipeline"]["centurion"]["status"], "completed")


class PrepareTest(unittest.TestCase):
    def test_prepare_copies_the_fixture_twice_per_pair_and_names_the_claude_side(self):
        with TemporaryDirectory() as root:
            directory = Path(root) / "d"
            code, out = quiet(compare.prepare, directory)
            self.assertEqual(code, 0)
            state = compare.load_state(directory)
            self.assertEqual(list(state["pairs"]), list(compare.PAIRS))
            for record in state["pairs"].values():
                for side in ("claude", "centurion"):
                    repo = Path(record[f"{side}_repo"])
                    self.assertTrue((repo / "tests" / "test_ttt.c").exists())
                    self.assertFalse((repo / "build").exists())
                    self.assertEqual(compare.git(repo, "rev-parse", "HEAD").stdout.strip(), record[f"{side}_base"])
            self.assertIn(f"start Claude Code in {state['pairs']['pipeline']['claude_repo']} and run", out)
            self.assertIn('pipeline.js with args {"units": ["board", "rules", "render", "computer"]}', out)
            self.assertEqual(quiet(compare.prepare, directory)[0], 1)  # not over a prepared folder

    def test_the_state_holds_ids_counts_and_amounts_only(self):
        with TemporaryDirectory() as root:
            directory = Path(root) / "d"
            quiet(compare.prepare, directory)
            state = compare.load_state(directory)
            state["pairs"]["pipeline"]["centurion"] = {"run_id": "r", "status": "completed", "cost_usd": 0.1,
                                                       "calls": 6, "phases": [], "result": {"functions": 3},
                                                       "error_code": None}
            compare.save_state(directory, state)
            record = claude_record(Path(root) / "wf.json", [], 6, {"functions": 3})
            code, out = quiet(compare.main, ["compare", str(directory), "pipeline", "--claude-record", str(record),
                                             "--claude-usd", "0.2"])
            self.assertEqual(code, 0, out)
            self.assertIn("pipeline: match (structure match, end state match)", out)
            saved = json.loads((directory / compare.STATE).read_text())["pairs"]["pipeline"]
            self.assertEqual(set(saved["claude"]), {"run_id", "status", "calls", "phases", "cost_usd"})
            self.assertEqual(saved["verdict"]["spent_usd"], 0.3)
            self.assertIn("pipeline: match, 0.30 USD", quiet(compare.main, ["summary", str(directory)])[1])


def listed(root, *programs):
    """A home's `config.toml` that lists the folder @p root and the programs the agents' command prefixes name, so
    that no start of a test waits for a person."""
    lines = ['[grant_folder."test"]\npath = %s\n' % json.dumps(str(Path(root).resolve()))]
    for name in programs:
        lines.append('[grant_program."%s"]\npath = %s\n' % (name, json.dumps(os.path.realpath(shutil.which(name, path="/usr/bin:/bin")))))
    return "".join(lines)


class RunTest(unittest.TestCase):
    """The Centurion side of one pair, run through `js2lua.py --run` against the fake claude."""

    @classmethod
    def setUpClass(cls):
        missing = [str(p) for p in (CENTURION, FAKE_CLAUDE) if not p.exists()]
        if not missing:
            return
        if os.environ.get("CENTURION_REQUIRE_RUN") == "1":
            raise AssertionError("CENTURION_REQUIRE_RUN=1 and these are missing: " + ", ".join(missing))
        raise unittest.SkipTest("needs the centurion binary and the fake claude: " + ", ".join(missing))

    def test_the_centurion_side_records_the_run_and_its_calls(self):
        with TemporaryDirectory() as root:
            root = Path(root).resolve()
            database = str(root / "centurion.db")
            (root / "config.toml").write_text(listed(root, "make", "cc"))
            env = dict(os.environ, CENTURION_CLAUDE=str(FAKE_CLAUDE), CENTURION_HOME=str(root),
                       CENTURION_WORKTREES=str(root), CENTURION_BIN=str(CENTURION))
            subprocess.run([str(CENTURION), "--database", database, "db", "migrate"], env=env, check=True,
                           capture_output=True)
            directory = root / "d"
            run = lambda *words: subprocess.run([sys.executable, str(HERE / "compare.py"), *words], env=env,
                                                capture_output=True, text=True, check=False)
            self.assertEqual(run("prepare", str(directory)).returncode, 0)
            side = run("centurion", str(directory), "pipeline", "--database", database, "--local")
            self.assertEqual(side.returncode, 0, side.stdout + side.stderr)
            self.assertIn("under a run cost ceiling of 10.00 USD", side.stdout)
            record = compare.load_state(directory)["pairs"]["pipeline"]["centurion"]
            self.assertEqual(record["status"], "completed")
            self.assertEqual(record["calls"], 8)  # four items of two stages, in four child runs
            self.assertEqual(record["result"]["units"], 4)
            # The run's agents worked in its own worktree of the pair's copy, where the end state is read.
            self.assertEqual(Path(record["worktree"]).name, record["run_id"])
            self.assertTrue(Path(record["worktree"], "Makefile").exists())
            self.assertEqual(run("centurion", str(directory), "pipeline", "--database", database,
                                 "--local").returncode, 1)  # one run a side


class SandboxTest(unittest.TestCase):
    """The commands the scripts' agents need run in the sandbox a call with commands gets: no network, and writes only
    in the run's worktree and the call's own temporary directory. The fake claude stands in for Claude Code, and a
    Seatbelt profile built from the sandbox settings it was given stands in for Claude Code's sandbox."""

    @classmethod
    def setUpClass(cls):
        missing = [str(p) for p in (CENTURION, FAKE_CLAUDE) if not p.exists()]
        if missing and os.environ.get("CENTURION_REQUIRE_RUN") == "1":
            raise AssertionError("CENTURION_REQUIRE_RUN=1 and these are missing: " + ", ".join(missing))
        if missing:
            raise unittest.SkipTest("needs the centurion binary and the fake claude: " + ", ".join(missing))
        if sys.platform != "darwin" or not Path("/usr/bin/sandbox-exec").exists():
            raise unittest.SkipTest("the Seatbelt profile needs macOS")

    def test_the_command_prefixes_build_and_test_in_the_sandbox_with_no_network(self):
        with TemporaryDirectory() as root:
            root = Path(root).resolve()
            log = root / "calls.log"
            wrapper = root / "claude"
            # Each call's argument vector, working directory and environment, which Centurion clears for the call; the
            # prompt gets the fake's plain-text answer, so the run reaches the calls with commands.
            wrapper.write_text(f"#!{sys.executable}\nimport os, sys\nargs = sys.argv[1:]\n"
                               f"with open({str(log)!r}, 'a') as out:\n"
                               "    out.write('call\\ncwd=' + os.getcwd() + '\\n')\n"
                               "    out.writelines('arg=' + a.replace('\\n', ' ') + '\\n' for a in args)\n"
                               "    out.writelines(f'env={k}={v}\\n' for k, v in os.environ.items())\n"
                               "if args and args[-1] != '--version':\n    args[-1] += ' ok-text'\n"
                               f"os.execv({str(FAKE_CLAUDE)!r}, [{str(FAKE_CLAUDE)!r}] + args)\n")
            wrapper.chmod(0o755)
            database = str(root / "centurion.db")
            (root / "config.toml").write_text(listed(root, "make", "cc"))
            env = dict(os.environ, CENTURION_CLAUDE=str(wrapper), CENTURION_HOME=str(root),
                       CENTURION_WORKTREES=str(root / "worktrees"), CENTURION_BIN=str(CENTURION))
            subprocess.run([str(CENTURION), "--database", database, "db", "migrate"], env=env, check=True,
                           capture_output=True)
            directory = root / "d"
            run = lambda *words: subprocess.run([sys.executable, str(HERE / "compare.py"), *words], env=env,
                                                capture_output=True, text=True, check=False)
            self.assertEqual(run("prepare", str(directory)).returncode, 0)
            side = run("centurion", str(directory), "plan-build-fix", "--database", database, "--local")
            self.assertIn("plan-build-fix: ", side.stdout, side.stdout + side.stderr)
            calls = [self.parse(block) for block in log.read_text().split("call\n")[1:]]
            builds = [call for call in calls if "--settings" in call["args"]]
            self.assertTrue(builds, "no call with commands")
            call = builds[0]
            allowed = call["args"][call["args"].index("--allowedTools") + 1].split(",")
            for prefix in compare.COMMAND_PREFIXES:
                self.assertIn(f"Bash({prefix}:*)", allowed)
            sandbox = json.loads(call["args"][call["args"].index("--settings") + 1])["sandbox"]
            self.assertTrue(sandbox["enabled"])
            self.assertFalse(sandbox["allowUnsandboxedCommands"])
            self.assertEqual(sandbox["network"]["allowedDomains"], [])
            self.assertFalse(sandbox["network"]["allowLocalBinding"])
            worktree = Path(call["cwd"])
            self.assertEqual(worktree.name, compare.load_state(directory)["pairs"]["plan-build-fix"]["centurion"]
                             ["run_id"])
            # The call's temporary directory is removed when it ends: make it again for the commands.
            tmpdir = Path(call["env"]["TMPDIR"])
            tmpdir.mkdir(parents=True, exist_ok=True)
            writable = [worktree, tmpdir] + [Path(p) for p in sandbox["filesystem"]["allowWrite"]]
            profile = root / "sandbox.sb"
            profile.write_text("(version 1)\n(allow default)\n(deny network*)\n(deny file-write*)\n(allow file-write* "
                               + " ".join(f'(subpath "{p.resolve()}")' for p in writable)
                               + ' (literal "/dev/null") (literal "/dev/tty") (subpath "/dev/fd"))\n')
            sandboxed = lambda *words: subprocess.run(["/usr/bin/sandbox-exec", "-f", str(profile), *words],
                                                      cwd=worktree, env=call["env"], capture_output=True, text=True,
                                                      check=False)
            stubs = sandboxed("make", "test")
            self.assertRegex(stubs.stdout, r"\d+ checks, \d+ failed", stubs.stderr)  # it built; the stubs fail
            solve(worktree)
            for words in (["make", "test"], ["make", "ttt"],
                          ["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-pedantic", "-Iinclude", "-fsyntax-only",
                           "src/board.c"]):
                done = sandboxed(*words)
                self.assertEqual(done.returncode, 0, (words, done.stdout, done.stderr))
            # A write outside the worktree and the temporary directory is refused.
            outside = sandboxed("cc", "-std=c11", "-Iinclude", "-c", "src/board.c", "-o", str(root / "outside.o"))
            self.assertNotEqual(outside.returncode, 0)
            self.assertFalse((root / "outside.o").exists())

    @staticmethod
    def parse(block):
        call = {"args": [], "env": {}, "cwd": None}
        for line in block.splitlines():
            if line.startswith("cwd="):
                call["cwd"] = line[len("cwd="):]
            elif line.startswith("arg="):
                call["args"].append(line[len("arg="):])
            elif line.startswith("env="):
                name, _, value = line[len("env="):].partition("=")
                call["env"][name] = value
        return call


if __name__ == "__main__":
    unittest.main()
