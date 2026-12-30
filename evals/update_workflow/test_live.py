"""The live runner without a model: the plan it prints, what it refuses, and one run with a stand-in host."""
import contextlib
import io
import os
import tempfile
import unittest

from evals.author_workflow import live as author_live

from . import cases, live
from .__main__ import main
from .support import needs_binary


def run(*argv, env=None, runner=None):
    out, err = io.StringIO(), io.StringIO()
    with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
        code = main(["live", *argv], env=env if env is not None else {}, runner=runner)
    return code, out.getvalue(), err.getvalue()


class PlanTest(unittest.TestCase):
    def test_the_dry_run_plans_these_cases_with_this_skill_and_starts_nothing(self):
        def never(*_):
            raise AssertionError("a dry run starts nothing")
        code, out, _ = run("--dry-run", "--host", "all", "--runs", "1", runner=never)
        self.assertEqual(code, 0)
        self.assertIn("claude removed-tool run 1", out)
        self.assertIn("codex wider-grant run 1", out)
        self.assertNotIn("author", out.split("claude -p")[0])
        self.assertIn("10 trials: at most 25.00 USD", out)

    def test_it_refuses_without_live(self):
        code, _, err = run("--out", "/nonexistent")
        self.assertEqual(code, 2)
        self.assertIn("--live", err)

    def test_it_refuses_a_plan_over_its_ceiling(self):
        with tempfile.TemporaryDirectory() as scratch:
            code, _, err = run("--live", "--out", scratch, "--host", "claude", "--max-usd", "10")
        self.assertEqual(code, 2)
        self.assertIn("--max-usd", err)

    def test_the_prompt_names_the_skill_of_each_host(self):
        case = cases.load("removed-tool")
        self.assertIn("update-workflow skill", live.hosts.skill_prompt(case, "/t", "claude", "PACKET"))
        self.assertIn(os.path.join("update-workflow", "SKILL.md"),
                      live.hosts.skill_prompt(case, "/t", "codex", "PACKET"))


@needs_binary()
class RunOneTest(unittest.TestCase):
    def test_a_run_is_built_and_graded_by_this_suite(self):
        args = type("Args", (), {"trial_usd": 5.0, "max_tokens": 2000000})()
        with tempfile.TemporaryDirectory() as out:
            result, checks = author_live.run_one(
                "claude", cases.load("nothing-to-change"), 1, out, dict(os.environ), args, "tag",
                runner=lambda *_: (0, "{}", "", 0), suite=live.SUITE)
        self.assertEqual(result["case"], "nothing-to-change")
        names = [c["name"] for c in checks]
        self.assertIn("nothing_reported", names)
        self.assertIn("outside_writes", names)


if __name__ == "__main__":
    unittest.main()
