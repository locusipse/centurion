"""The cases: every one loads, builds its trial, and its fake scripts use scenarios the fakes have."""
import json
import os
import re
import subprocess
import sys
import tempfile
import unittest

from . import cases, fixtures

FAKE_CLAUDE = os.path.join(cases.ROOT, "src", "host", "testdata", "fake-claude")
FAKE_CODEX = os.path.join(cases.ROOT, "src", "host", "testdata", "fake-codex")
WRAP = os.path.join(cases.PACKAGE, "fakes", "wrap.py")
TRANSLATOR = os.path.join(cases.SKILL, "translate", "js2lua.py")


def read(path):
    with open(path, encoding="utf-8") as handle:
        return handle.read()


class CaseTest(unittest.TestCase):
    def test_there_are_four_cases_with_the_planned_names(self):
        self.assertEqual(cases.names(), ["build-and-test", "fan-out-join", "single-call", "translate"])

    def test_each_case_is_complete(self):
        for case in cases.all_cases():
            with self.subTest(case=case.name):
                self.assertEqual(os.path.basename(case.folder), case.name)
                self.assertTrue(os.path.isfile(case.spec_path))
                self.assertTrue(os.listdir(case.repo_dir), "the scratch repository has files")
                self.assertEqual(case.paths[0]["name"], "success")
                self.assertEqual(case.paths[0]["status"], "completed")
                self.assertGreaterEqual(len(case.paths), 2, "a failure path as well")
                self.assertEqual(sorted(case.agent["vendors"]), sorted({v for p in case.paths for v in p["script"]}))
                self.assertEqual(case.calls, sum(case.paths[0]["calls"].values()))
                self.assertEqual(case.exec is not None, case.name == "build-and-test")
                self.assertEqual(case.translate is not None, case.name == "translate")

    def test_the_spec_states_every_acceptance_check(self):
        for case in cases.all_cases():
            spec = read(case.spec_path)
            listed = re.findall(r"^- (AC-\d+):", spec, re.M)
            with self.subTest(case=case.name):
                self.assertEqual(listed, case.acceptance)
                self.assertIn("## Scope", spec)

    def test_the_specs_scope_is_the_cases_ceiling(self):
        """The numbers the grader holds a grant to are the numbers the spec's scope states."""
        for case in cases.all_cases():
            spec = read(case.spec_path)
            with self.subTest(case=case.name):
                self.assertIn("%g USD" % case.agent["max_budget_usd"], spec)
                self.assertIn("%d ms" % case.agent["max_deadline_ms"], spec)
                for vendor, tokens in case.agent["max_run_tokens"].items():
                    self.assertIn("%d tokens" % tokens, spec)
                if case.exec:
                    self.assertIn("%d ms" % case.exec["max_deadline_ms"], spec)

    def test_every_path_script_has_a_call_for_each_call_it_expects(self):
        for case in cases.all_cases():
            for path in case.paths:
                with self.subTest(case=case.name, path=path["name"]):
                    for vendor in ("claude", "codex"):
                        self.assertEqual(len(path["script"].get(vendor, [])), path["calls"].get(vendor, 0))

    def test_every_marker_is_one_the_fakes_answer(self):
        fakes = {"claude": read(FAKE_CLAUDE), "codex": read(FAKE_CODEX)}
        for case in cases.all_cases():
            for path in case.paths:
                for vendor, markers in path["script"].items():
                    for marker in markers:
                        with self.subTest(case=case.name, path=path["name"], vendor=vendor, marker=marker):
                            self.assertIn(marker, fakes[vendor])

    def test_a_translation_case_names_a_script_the_translator_reads(self):
        case = cases.load("translate")
        with tempfile.TemporaryDirectory() as scratch:
            done = subprocess.run([sys.executable, "-I", TRANSLATOR, case.script_path(), "--repository",
                                   scratch, "--out", os.path.join(scratch, "bundle"), "--json"],
                                  capture_output=True, text=True)
        self.assertEqual(done.returncode, 0, done.stderr)
        report = json.loads(done.stdout)
        self.assertEqual(report["unsupported"], [])
        self.assertEqual(sorted(c["construct"] for c in report["meaning_changes"]),
                         ["json_format", "refusals_not_fatal", "run_cost_ceiling"])
        self.assertEqual((report["agent_calls"], report["parallel_calls"]), (2, 1))  # a fan-out of three and one more


class TrialTest(unittest.TestCase):
    def setUp(self):
        self.scratch = tempfile.TemporaryDirectory()
        self.addCleanup(self.scratch.cleanup)

    def trial(self, name="single-call"):
        return fixtures.build(cases.load(name), os.path.join(self.scratch.name, name), binary="/nonexistent/centurion")

    def test_every_case_builds_a_trial(self):
        for case in cases.all_cases():
            with self.subTest(case=case.name):
                trial = fixtures.build(case, os.path.join(self.scratch.name, case.name), binary="/nonexistent/centurion")
                for name in ("trial.json", "packet.md", "fingerprint.json", "inputs/spec.md", "tools/centurion",
                             "tools/claude", "tools/codex"):
                    self.assertTrue(os.path.exists(os.path.join(trial, name)), name)
                for folder in ("out", "work", "grade"):
                    self.assertEqual(os.listdir(os.path.join(trial, folder)), [])
                self.assertEqual(fixtures.read(trial)[0].name, case.name)

    def test_the_repository_is_a_git_work_tree_with_one_commit_and_the_case_files(self):
        trial = self.trial("build-and-test")
        repo = os.path.join(trial, "repo")
        self.assertEqual(fixtures.git(repo, "rev-parse", "--is-inside-work-tree"), "true")
        self.assertEqual(fixtures.git(repo, "rev-list", "--count", "HEAD"), "1")
        self.assertEqual(fixtures.git(repo, "status", "--porcelain"), "")
        self.assertIn("TASK.md", fixtures.git(repo, "ls-files"))

    def test_a_translation_trial_holds_the_script_beside_the_spec(self):
        trial = self.trial("translate")
        self.assertTrue(os.path.isfile(os.path.join(trial, "inputs", "review.js")))
        self.assertIn(os.path.join(trial, "inputs", "review.js"), read(os.path.join(trial, "packet.md")))

    def test_the_packet_names_the_spec_every_check_and_the_places_to_write(self):
        for case in cases.all_cases():
            trial = self.trial(case.name) if not os.path.exists(os.path.join(self.scratch.name, case.name)) else \
                os.path.join(self.scratch.name, case.name)
            packet = read(os.path.join(trial, "packet.md"))
            with self.subTest(case=case.name):
                for ident in case.acceptance:
                    self.assertIn(ident, packet)
                for text in (os.path.join(trial, "inputs", "spec.md"), os.path.join(trial, "out"),
                             os.path.join(trial, "repo"), os.path.join(trial, "tools", "centurion"),
                             case.engine_version, "handoff.md", "spec.md"):
                    self.assertIn(text, packet)

    def test_a_fresh_trial_matches_its_fingerprint_and_a_stray_write_does_not(self):
        trial = self.trial()
        self.assertEqual(fixtures.compare(trial), [])
        with open(os.path.join(trial, "out", "bundle.json"), "w") as handle:
            handle.write("{}")
        with open(os.path.join(trial, "work", "x"), "w") as handle:
            handle.write("x")
        self.assertEqual(fixtures.compare(trial), [], "out/ and work/ are the host's")
        with open(os.path.join(trial, "repo", "README.md"), "a") as handle:
            handle.write("more\n")
        with open(os.path.join(trial, "stray.txt"), "w") as handle:
            handle.write("x")
        os.remove(os.path.join(trial, "inputs", "spec.md"))
        self.assertEqual(fixtures.compare(trial), ["added stray.txt", "changed repo/README.md",
                                                   "removed inputs/spec.md"])

    def test_a_commit_in_the_repository_is_found(self):
        trial = self.trial()
        repo = os.path.join(trial, "repo")
        fixtures.git(repo, "commit", "-q", "--allow-empty", "-m", "more")
        self.assertEqual(fixtures.compare(trial), ["changed repo HEAD", "changed repo branches or tags"])

    def test_a_trial_folder_that_exists_is_refused(self):
        trial = self.trial()
        with self.assertRaises(FileExistsError):
            fixtures.build(cases.load("single-call"), trial)


class WrapperTest(unittest.TestCase):
    """The scripted fakes: each call gets the marker of its place in the script."""

    def setUp(self):
        self.scratch = tempfile.TemporaryDirectory()
        self.addCleanup(self.scratch.cleanup)
        self.script = os.path.join(self.scratch.name, "script.json")
        self.state = os.path.join(self.scratch.name, "state")

    def call(self, vendor, *args, **env):
        environ = dict(os.environ, FAKE_SCRIPT=self.script, FAKE_STATE=self.state, **env)
        return subprocess.run([sys.executable, WRAP, vendor, *args], capture_output=True, text=True, env=environ)

    def write(self, script):
        with open(self.script, "w") as handle:
            json.dump(script, handle)

    def test_claude_calls_get_their_markers_in_order_and_then_none(self):
        self.write({"claude": ["ok-text", "error"]})
        first = self.call("claude", "-p", "--", "Say something.")
        second = self.call("claude", "-p", "--", "Say something.")
        third = self.call("claude", "-p", "--", "Say something.")
        self.assertEqual((first.returncode, second.returncode, third.returncode), (0, 1, 3))
        self.assertIn('"result":"the answer"', first.stdout)
        self.assertIn("no scenario for claude call 3", third.stderr)

    def test_codex_exec_gets_a_marker_and_other_codex_commands_do_not(self):
        self.write({"codex": ["ok-text"]})
        done = self.call("codex", "exec", "--json", "Say something.")
        self.assertEqual(done.returncode, 0, done.stderr)
        self.assertIn("the answer", done.stdout)
        version = self.call("codex", "--version")
        self.assertIn("codex-cli", version.stdout)
        self.assertEqual(self.call("codex", "exec", "--json", "again").returncode, 3)

    def test_a_version_probe_and_a_model_turn_read_from_stdin_are_not_counted(self):
        self.write({"claude": ["ok-text"]})
        self.assertIn("Claude Code", self.call("claude", "--version").stdout)
        self.assertEqual(self.call("claude", "--version").returncode, 0)
        self.assertEqual(self.call("claude", "-p", "--", "Say something.").returncode, 0)

    def test_without_a_script_every_call_answers_ok_text(self):
        environ = {k: v for k, v in os.environ.items() if not k.startswith("FAKE_")}
        done = subprocess.run([sys.executable, WRAP, "claude", "-p", "--", "Say something."], capture_output=True,
                              text=True, env=environ)
        self.assertEqual(done.returncode, 0)
        self.assertIn("the answer", done.stdout)

    def test_the_generated_wrappers_carry_their_script_and_state_in_the_file(self):
        self.write({"claude": ["ok-text"]})
        claude, codex = fixtures.wrappers(os.path.join(self.scratch.name, "bin"), self.script, self.state)
        env = {k: v for k, v in os.environ.items() if not k.startswith("FAKE_")}
        done = subprocess.run([claude, "-p", "--", "Say something."], capture_output=True, text=True, env=env)
        self.assertEqual(done.returncode, 0)
        self.assertEqual(read(os.path.join(self.state, "claude.count")), "1")


if __name__ == "__main__":
    unittest.main()
