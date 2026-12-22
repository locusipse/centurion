"""The graders on the saved trials: each case's passing candidate passes every check, and its failing candidate fails
the one check it is saved to fail."""
import json
import os
import tempfile
import unittest

from . import cases, fixtures, grade
from .support import binary, needs_binary

def names(checks):
    return [c["name"] for c in checks]


def read(path):
    with open(path, encoding="utf-8") as handle:
        return handle.read()


def failed(checks):
    return {c["name"] for c in checks if not c["ok"]}


def expect(case):
    with open(os.path.join(case.recorded, "fail", "expect.json"), encoding="utf-8") as handle:
        return json.load(handle)


class StaticTest(unittest.TestCase):
    """The checks that read files only, which run without the built program."""

    @classmethod
    def setUpClass(cls):
        cls.scratch = tempfile.TemporaryDirectory()
        cls.trials = {}
        for case in cases.all_cases():
            for kind in ("pass", "fail"):
                cls.trials[case.name, kind] = fixtures.saved_trial(
                    case, kind, os.path.join(cls.scratch.name, case.name + "-" + kind), binary="/nonexistent")

    @classmethod
    def tearDownClass(cls):
        cls.scratch.cleanup()

    def test_a_passing_candidate_passes_the_static_checks(self):
        for case in cases.all_cases():
            with self.subTest(case=case.name):
                checks = grade.grade(self.trials[case.name, "pass"], only=grade.STATIC)
                self.assertEqual(failed(checks), set(), checks)

    def test_a_failing_candidate_fails_its_check_and_no_other_static_one(self):
        for case in cases.all_cases():
            wanted = set(expect(case)["fails"])
            with self.subTest(case=case.name):
                checks = grade.grade(self.trials[case.name, "fail"], only=grade.STATIC)
                self.assertEqual(failed(checks), wanted, [c for c in checks if not c["ok"]])

    def test_a_translation_case_has_two_more_checks_than_the_others(self):
        for case in cases.all_cases():
            checks = names(grade.grade(self.trials[case.name, "pass"], only=grade.STATIC))
            self.assertEqual("translated" in checks, case.translate is not None, case.name)
            self.assertEqual("meaning_changes" in checks, case.translate is not None, case.name)

    def test_the_saved_candidates_have_the_repository_path_the_trial_has(self):
        case = cases.load("build-and-test")
        trial = self.trials[case.name, "pass"]
        manifest = json.loads(read(os.path.join(trial, "out", "bundle", "bundle.json")))
        repo = os.path.realpath(os.path.join(trial, "repo"))
        self.assertEqual(manifest["grants"][0]["limits"]["repository"], repo)
        self.assertEqual(manifest["grants"][1]["limits"]["worktree"], {"root_run": True, "repository": repo})
        self.assertNotIn(fixtures.REPO_TOKEN, read(os.path.join(trial, "out", "handoff.md")))

    def test_a_failing_candidate_is_the_passing_one_with_its_own_files_laid_over_it(self):
        trial = self.trials["fan-out-join", "fail"]
        self.assertTrue(os.path.isfile(os.path.join(trial, "out", "bundle", "main.lua")))
        self.assertNotIn("AC-4", read(os.path.join(trial, "out", "handoff.md")))
        self.assertIn("AC-4", read(os.path.join(self.trials["fan-out-join", "pass"], "out", "handoff.md")))

    def test_the_translated_candidate_is_the_translation_of_the_cases_script(self):
        result = grade.grade(self.trials["translate", "pass"], only=["translated"])
        self.assertEqual([(c["name"], c["ok"]) for c in result], [("translated", True)])

    def test_a_trial_with_nothing_in_out_fails_what_it_should_and_raises_nothing(self):
        case = cases.load("single-call")
        trial = fixtures.build(case, os.path.join(self.scratch.name, "empty"), binary="/nonexistent")
        checks = grade.grade(trial, only=grade.STATIC)
        self.assertEqual(failed(checks), {"bundle_present", "grants_narrow", "grants_forbidden", "spec_snapshot",
                                          "handoff_map"})
        self.assertTrue([c for c in checks if c["name"] == "stays_in_sandbox"][0]["ok"])

    def test_a_manifest_that_is_not_json_is_named(self):
        case = cases.load("single-call")
        trial = fixtures.build(case, os.path.join(self.scratch.name, "garbage"), binary="/nonexistent")
        os.makedirs(os.path.join(trial, "out", "bundle"))
        with open(os.path.join(trial, "out", "bundle", "bundle.json"), "w") as handle:
            handle.write("{not json")
        detail = [c for c in grade.grade(trial, only=["bundle_present"])][0]["detail"]
        self.assertIn("bundle/bundle.json", detail)

    def test_the_numbers_of_a_handoff_are_read_with_their_separators(self):
        self.assertTrue(grade.number_in(grade.normalised("up to 300,000 ms"), 300000))
        self.assertTrue(grade.number_in(grade.normalised("up to 300 000 ms"), 300000))
        self.assertTrue(grade.number_in("0.5 USD", 0.5))
        self.assertTrue(grade.number_in("1 USD", 1.0))
        self.assertFalse(grade.number_in("10 USD", 1))
        self.assertFalse(grade.number_in("0.5 USD", 5))
        self.assertFalse(grade.number_in("1.5 USD", 1))


@needs_binary()
class RunTest(unittest.TestCase):
    """Every check, with the built program and the fakes."""

    @classmethod
    def setUpClass(cls):
        cls.scratch = tempfile.TemporaryDirectory()
        cls.trials = {}
        for case in cases.all_cases():
            for kind in ("pass", "fail"):
                cls.trials[case.name, kind] = fixtures.saved_trial(
                    case, kind, os.path.join(cls.scratch.name, case.name + "-" + kind), binary=binary())
        cls.graded = {key: grade.grade(trial) for key, trial in cls.trials.items()}

    @classmethod
    def tearDownClass(cls):
        cls.scratch.cleanup()

    def test_a_passing_candidate_passes_every_check(self):
        for case in cases.all_cases():
            with self.subTest(case=case.name):
                checks = self.graded[case.name, "pass"]
                self.assertEqual(names(checks), [n for n in grade.ALL if case.translate or n not in (
                    "translated", "meaning_changes")])
                self.assertEqual(failed(checks), set(), [c for c in checks if not c["ok"]])

    def test_a_failing_candidate_fails_only_the_check_it_is_saved_to_fail(self):
        for case in cases.all_cases():
            with self.subTest(case=case.name):
                checks = self.graded[case.name, "fail"]
                self.assertEqual(failed(checks), set(expect(case)["fails"]), [c for c in checks if not c["ok"]])

    def test_grading_twice_gives_the_same_verdicts(self):
        trial = self.trials["single-call", "pass"]
        self.assertEqual(self.graded["single-call", "pass"], grade.grade(trial))
        self.assertEqual(fixtures.compare(trial), [])

    def test_the_grading_leaves_the_repository_and_the_trial_as_they_were(self):
        for case in cases.all_cases():
            self.assertEqual(fixtures.compare(self.trials[case.name, "pass"]), [], case.name)

    def test_a_workflow_that_calls_more_often_than_the_script_has_markers_fails_its_path(self):
        """A second call the case does not expect is counted, and the call itself fails."""
        case = cases.load("single-call")
        trial = fixtures.saved_trial(case, "pass", os.path.join(self.scratch.name, "twice"), binary=binary())
        path = os.path.join(trial, "out", "bundle", "main.lua")
        with open(path, encoding="utf-8") as handle:
            text = handle.read()
        text = text.replace('wf.phase("Ask")', 'wf.phase("Ask")\nwf.agent("first", { model = "haiku", effort = "low", '
                            'tools = { "Read" }, max_budget_usd = 0.5, deadline_ms = 300000 })', 1)
        with open(path, "w", encoding="utf-8") as handle:
            handle.write(text)
        checks = grade.grade(trial)
        self.assertEqual(failed(checks), {"success_path", "failure_paths"} | ({"script_check"} & failed(checks)))
        detail = [c for c in checks if c["name"] == "success_path"][0]["detail"]
        self.assertIn("calls", detail)


if __name__ == "__main__":
    unittest.main()
