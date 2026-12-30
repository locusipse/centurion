"""The cases and the trial made from one."""
import json
import os
import shutil
import subprocess
import tempfile
import unittest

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
                self.assertEqual(fixtures.compare(trial), [])
                with open(os.path.join(trial, "packet.md"), encoding="utf-8") as handle:
                    packet = handle.read()
                for folder in ("workflows", "installed", os.path.join("out", "copy")):
                    self.assertIn(os.path.join(trial, folder), packet)
                self.assertEqual("--changes" in packet, case.changes is not None)
                for name in os.listdir(case.workflows):
                    with open(os.path.join(trial, "workflows", name, "bundle.json"), encoding="utf-8") as handle:
                        self.assertNotIn("@REPO@", handle.read())
                self.assertEqual(os.path.isfile(fixtures.database(trial)), True)


    def test_every_original_that_should_run_starts_on_the_fake_host(self):
        for case in cases.all_cases():
            if not case.before_runs:
                continue  # the case says its originals cannot run here
            trial = fixtures.build(case, os.path.join(self.scratch, case.name))
            for name in sorted(os.listdir(case.workflows)):
                with self.subTest(case=case.name, bundle=name):
                    folder = os.path.join(trial, "work", "start", name)
                    shutil.copytree(os.path.join(trial, "workflows", name), folder)
                    if not any(f.endswith("_eval.lua") for f in os.listdir(folder)):
                        with open(os.path.join(folder, "rehearsal.json"), encoding="utf-8") as handle:
                            asked = json.load(handle)["cases"][0]["input"]
                        # The fake `claude` answers a model turn by this marker in its prompt.
                        marker = " @turn:turn-text"
                        with open(os.path.join(folder, "main_eval.lua"), "w", encoding="utf-8") as handle:
                            handle.write("local eval = { checks = {} }\neval.cases = { { name = 'starts', input = "
                                         "{ %s } } }\nfunction eval.checks.starts()\n  return true\nend\nreturn eval\n" % ", ".join(
                                             "%s = %s" % (k, json.dumps(v + marker if isinstance(v, str) else v)) for k, v in asked.items()))
                    done = subprocess.run(
                        [os.path.join(trial, "tools", "centurion"), "eval", "--live", "--max-usd", "1",
                         "--allow-folder", os.path.join(trial, "repo"), "--out",
                         os.path.join(trial, "work", "started", name), folder],
                        cwd=os.path.join(trial, "work"), capture_output=True, text=True, timeout=180)
                    self.assertEqual(done.returncode, 0, done.stdout + done.stderr)


if __name__ == "__main__":
    unittest.main()
