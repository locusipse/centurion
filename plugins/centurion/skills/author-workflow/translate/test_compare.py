#!/usr/bin/env python3
"""Tests of compare.py, the live comparison check, offline: no model is called. The run test drives the Centurion side
against the fake claude and is skipped without the built binary, unless CENTURION_REQUIRE_RUN=1."""

import io
import json
import os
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
FIXED = "def mean(values):\n    return sum(values) / len(values) if values else None\n\n\n" \
        "def median(values):\n    o = sorted(values)\n    n = len(o)\n" \
        "    return o[n // 2] if n % 2 else (o[n // 2 - 1] + o[n // 2]) / 2\n\n\n" \
        "def spread(values):\n    return max(values) - min(values) if values else 0\n"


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
                                      command_prefixes=[compare.COMMAND_PREFIX.split()])
            self.assertTrue(result["ok"], (name, result.get("problems")))

    def test_the_shapes_are_a_fan_out_a_pipeline_and_a_sequence(self):
        fan_out = js2lua.translate((compare.SCRIPTS / "fan-out-verify.js").read_text(), None, 1, "/abs/repo",
                                   command_prefixes=[compare.COMMAND_PREFIX.split()])
        self.assertEqual(list(fan_out["children"]), ["compare-fan-out-verify-fn-review"])
        pipeline = js2lua.translate((compare.SCRIPTS / "pipeline.js").read_text(), None, 1, "/abs/repo")
        self.assertEqual(list(pipeline["children"]), ["compare-pipeline-pipe-1"])
        sequence = js2lua.translate((compare.SCRIPTS / "plan-build-fix.js").read_text(), None, 1, "/abs/repo",
                                    command_prefixes=[compare.COMMAND_PREFIX.split()])
        self.assertEqual(sequence["children"], {})

    def test_the_fixture_repository_fails_its_tests(self):
        with TemporaryDirectory() as root:
            compare.init_repository(Path(root) / "r")
            self.assertFalse(compare.end_state(Path(root) / "r", "HEAD")["tests_pass"])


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
            (one / "stats" / "__init__.py").write_text(FIXED)
            (two / "stats" / "__init__.py").write_text(FIXED)
            first, second = compare.end_state(one, base_one), compare.end_state(two, base_two)
            self.assertEqual(first, {"changed": ["stats/__init__.py"], "tests_pass": True})
            self.assertEqual(compare.compare_end_state(first, second), ("match", []))
            (two / "NOTES.md").write_text("fixed\n")
            self.assertEqual(compare.compare_end_state(first, compare.end_state(two, base_two))[0], "data_dependent")
            subprocess.run(["git", "-C", str(two), "checkout", "-q", "--", "stats"], check=True)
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
        state = self.state({"a": {"claude": {"cost_usd": 11.0}, "centurion": {"cost_usd": 1.0}},
                            "b": {"claude": {"cost_usd": 9.0}, "centurion": {"cost_usd": 0.5}},
                            "c": {"claude": {"cost_usd": 0.5}}})
        self.assertAlmostEqual(compare.ceiling_left(state, "c"), 30 - 22)
        state["pairs"]["c"]["claude"]["cost_usd"] = 3.0
        self.assertAlmostEqual(compare.ceiling_left(state, "c"), 30 - 24.5)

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
                    self.assertTrue((repo / "tests" / "test_stats.py").exists())
                    self.assertEqual(compare.git(repo, "rev-parse", "HEAD").stdout.strip(), record[f"{side}_base"])
            self.assertIn("pipeline.js in Claude Code with args", out)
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
            self.assertEqual(record["calls"], 6)  # three items of two stages, in three child runs
            self.assertEqual(record["result"]["functions"], 3)
            self.assertEqual(run("centurion", str(directory), "pipeline", "--database", database,
                                 "--local").returncode, 1)  # one run a side


if __name__ == "__main__":
    unittest.main()
