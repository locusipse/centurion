"""The command line: `python3 -m evals.author_workflow`."""
import contextlib
import io
import os
import tempfile
import unittest

from . import __main__ as cli
from . import cases, fixtures
from .support import binary, needs_binary


def run(*argv):
    out = io.StringIO()
    with contextlib.redirect_stdout(out):
        code = cli.main(list(argv))
    return code, out.getvalue()


class CommandLineTest(unittest.TestCase):
    def test_cases_lists_every_case_with_its_title(self):
        code, text = run("cases")
        self.assertEqual(code, 0)
        for case in cases.all_cases():
            self.assertIn(case.name, text)
            self.assertIn(case.title, text)

    def test_build_makes_a_trial_folder_and_prints_its_path(self):
        with tempfile.TemporaryDirectory() as scratch:
            code, text = run("build", "single-call", "--out", os.path.join(scratch, "t"))
            self.assertEqual(code, 0)
            self.assertEqual(text.strip(), os.path.realpath(os.path.join(scratch, "t")))
            self.assertTrue(os.path.isfile(os.path.join(scratch, "t", "packet.md")))


@needs_binary()
class GradeCommandTest(unittest.TestCase):
    def test_grade_exits_zero_for_a_passing_trial_and_one_for_a_failing_one(self):
        case = cases.load("single-call")
        with tempfile.TemporaryDirectory() as scratch:
            good = fixtures.saved_trial(case, "pass", os.path.join(scratch, "good"), binary=binary())
            bad = fixtures.saved_trial(case, "fail", os.path.join(scratch, "bad"), binary=binary())
            code, text = run("grade", good)
            self.assertEqual(code, 0)
            self.assertIn("PASS success_path", text)
            code, text = run("grade", bad)
            self.assertEqual(code, 1)
            self.assertIn("FAIL grants_narrow", text)


if __name__ == "__main__":
    unittest.main()
