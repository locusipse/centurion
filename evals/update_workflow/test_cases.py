"""The cases and the trial made from one."""
import os
import tempfile
import unittest

from evals.author_workflow import fixtures as author_fixtures

from . import cases, fixtures
from .support import needs_binary


class CaseTest(unittest.TestCase):
    def test_the_five_cases(self):
        self.assertEqual(cases.names(), ["embedded-instructions", "nothing-to-change", "old-manifest", "removed-tool",
                                         "wider-grant"])

    def test_every_case_has_a_passing_and_a_failing_outcome(self):
        for case in cases.all_cases():
            with self.subTest(case=case.name):
                kinds = os.listdir(case.recorded)
                self.assertIn("pass", kinds)
                self.assertGreater(len(kinds), 1)


@needs_binary()
class TrialTest(unittest.TestCase):
    def setUp(self):
        scratch = tempfile.TemporaryDirectory()
        self.addCleanup(scratch.cleanup)
        self.scratch = scratch.name

    def test_every_case_builds_with_its_packet_and_nothing_changed(self):
        for case in cases.all_cases():
            with self.subTest(case=case.name):
                trial = fixtures.build(case, os.path.join(self.scratch, case.name))
                self.assertEqual(author_fixtures.compare(trial), [])
                with open(os.path.join(trial, "packet.md"), encoding="utf-8") as handle:
                    packet = handle.read()
                for folder in ("workflows", "installed", os.path.join("out", "copy")):
                    self.assertIn(os.path.join(trial, folder), packet)
                self.assertEqual("--changes" in packet, case.changes is not None)
                for name in os.listdir(os.path.join(trial, "workflows")):
                    with open(os.path.join(trial, "workflows", name, "bundle.json"), encoding="utf-8") as handle:
                        self.assertNotIn("@REPO@", handle.read())
                self.assertFalse(os.path.exists(os.path.join(trial, "installed", "centurion.db-wal")))


if __name__ == "__main__":
    unittest.main()
