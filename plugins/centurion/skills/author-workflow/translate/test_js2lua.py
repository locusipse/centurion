"""Check the workflow script translator (ADR-0090): the translated Lua for the fixtures, the named list of unsupported
constructs, and, when the centurion binary exists, that translated bundles install and run to completion with the fake
claude. Run with `python3 plugins/centurion/skills/author-workflow/translate/test_js2lua.py`."""
from pathlib import Path
import json
import os
import subprocess
import sys
from tempfile import TemporaryDirectory
import unittest

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import js2lua  # noqa: E402

REPO = HERE.parents[4]
LIBRARY = HERE.parent / "library" / "agent-call"
FAKE_CLAUDE = REPO / "src" / "host" / "testdata" / "fake-claude"
CENTURION = Path(os.environ.get("CENTURION_BIN", REPO / "build" / "debug" / "bin" / "centurion"))


def fixture(name):
    return (HERE / "fixtures" / (name + ".js")).read_text(encoding="utf-8")


class TranslationTest(unittest.TestCase):
    def test_review_uses_thunks_and_the_verify_call(self):
        result = js2lua.translate(fixture("review"), None, 1, "/abs/repo")
        self.assertTrue(result["ok"], result)
        main = result["files"]["main.lua"]
        self.assertIn('require("centurion.workflow")', main)
        self.assertIn("js_parallel(js_map(concerns, function(c)", main)
        self.assertIn('wf.agent(("Check findings ok-verdict: "', main)
        self.assertIn('wf.phase("Review")', main)
        self.assertIn("local args = json.decode(workflow.input())", main)
        self.assertNotIn("setmetatable", main)  # not available in a bundle
        manifest = json.loads(result["files"]["bundle.json"])
        self.assertEqual(manifest["name"], "example-review-js")
        limits = manifest["grants"][0]["limits"]
        self.assertEqual(sorted(limits), ["efforts", "max_budget_usd", "max_deadline_ms", "models", "repository",
                                          "tools", "vendors"])
        self.assertEqual(limits["models"], ["haiku"])
        self.assertEqual(limits["tools"], ["Glob", "Grep", "Read"])
        self.assertEqual(limits["max_budget_usd"], 1)  # the default covers the calls that name none

    def test_then_becomes_a_post_function_run_on_every_slot(self):
        result = js2lua.translate(fixture("then-parallel"), None, 1, "/abs/repo")
        self.assertTrue(result["ok"], result)
        main = result["files"]["main.lua"]
        self.assertIn("function(r)", main)
        self.assertIn("js_or(r, function() return {status = \"incomplete\"} end)", main)

    def test_sequence_loops_and_logs(self):
        result = js2lua.translate(fixture("sequence"), None, 1, "/abs/repo")
        self.assertTrue(result["ok"], result)
        main = result["files"]["main.lua"]
        self.assertIn("for _i", main)
        self.assertIn("wf.log(", main)
        manifest = json.loads(result["files"]["bundle.json"])
        self.assertEqual(manifest["grants"][0]["limits"]["tools"], ["Glob", "Grep", "Read"])

    def test_unsupported_constructs_are_named_and_no_bundle_is_written(self):
        result = js2lua.translate(fixture("unsupported"), "unsupported-js", 1, "/abs/repo")
        self.assertFalse(result["ok"])
        constructs = sorted({c for c, _ in result["problems"]})
        for expected in ("unsupported_option:agentType", "global_call:Promise.all", "pipeline", "try_catch",
                         "global_call:Date.now"):
            self.assertIn(expected, constructs)
        self.assertNotIn("files", result)

    def test_unreadable_script_is_an_error_not_a_list(self):
        result = js2lua.translate("const = ;", "x", 1, "/abs/repo")
        self.assertFalse(result["ok"])
        self.assertIn("cannot read the script", result["error"])

    def test_grant_needs_a_repository_when_agents_run(self):
        result = js2lua.translate(fixture("review"), None, 1, None)
        self.assertFalse(result["ok"])
        self.assertIn("--repository", result["error"])

    def test_lua_strings_are_quoted_safely(self):
        self.assertEqual(js2lua.lua_quote('a"b\\c\nd'), '"a\\"b\\\\c\\nd"')
        self.assertEqual(js2lua.lua_name("end"), "u_end")
        self.assertEqual(js2lua.lua_name("wf"), "u_wf")

    def test_the_fixtures_translate_to_the_same_text_each_time(self):
        first = js2lua.translate(fixture("review"), None, 1, "/abs/repo")["files"]["main.lua"]
        second = js2lua.translate(fixture("review"), None, 1, "/abs/repo")["files"]["main.lua"]
        self.assertEqual(first, second)


@unittest.skipUnless(CENTURION.exists() and FAKE_CLAUDE.exists(), "needs the centurion binary and the fake claude")
class RunTest(unittest.TestCase):
    """Install the translated bundles and run them to completion with the fake claude (ADR-0085 test double)."""

    def centurion(self, database, *args, **env):
        environ = dict(os.environ, CENTURION_CLAUDE=str(FAKE_CLAUDE), **env)
        return subprocess.run([str(CENTURION), "--database", database, *args], capture_output=True, text=True,
                              env=environ, check=False)

    def test_three_translated_bundles_complete(self):
        cases = [("review", '{"focus":"ok-findings"}', "completed"),
                 ("sequence", '{"repos":["alpha","beta"]}', "completed"),
                 ("then-parallel", '{"repos":["alpha","beta"]}', "completed")]
        with TemporaryDirectory() as root:
            root = Path(root)
            repo = (root / "repo")
            repo.mkdir()
            repo = repo.resolve()
            subprocess.run(["git", "-C", str(repo), "init", "-q"], check=True)
            subprocess.run(["git", "-C", str(repo), "commit", "-q", "--allow-empty", "-m", "init"], check=True)
            worktrees = root / "worktrees"
            worktrees.mkdir()
            database = str(root / "centurion.db")
            env = {"CENTURION_WORKTREES": str(worktrees)}
            self.assertEqual(self.centurion(database, "db", "migrate", **env).returncode, 0)
            self.assertEqual(self.centurion(database, "bundle", "install", str(LIBRARY), **env).returncode, 0)
            for name, payload, outcome in cases:
                out = root / ("bundle-" + name)
                result = js2lua.main([str(HERE / "fixtures" / (name + ".js")), "--out", str(out),
                                      "--repository", str(repo), "--name", "fixture-" + name])
                self.assertEqual(result, 0, name)
                installed = self.centurion(database, "bundle", "install", str(out), **env)
                self.assertEqual(installed.returncode, 0, installed.stderr)
                bundle = json.loads((out / "bundle.json").read_text())
                run = self.centurion(database, "run", "start", f"{bundle['name']}@1", "--input", payload, "--wait",
                                     "--timeout", "60", "--local", **env)
                self.assertIn(outcome, run.stdout, name + ": " + run.stdout + run.stderr)


if __name__ == "__main__":
    unittest.main()
