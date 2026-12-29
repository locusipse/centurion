"""The skill, the agent and the validation reference still say what the graders rely on."""
import json
import os
import re
import unittest
from unittest import mock

from . import cases, grade, skill_lines


class SkillLinesTest(unittest.TestCase):
    def test_every_line_the_graders_rely_on_is_still_in_its_file(self):
        gone = skill_lines.missing()
        self.assertEqual(gone, [], "a grader relies on text that moved: " + "; ".join(
            "%s: %r (%s)" % g for g in gone))

    def test_a_line_that_wraps_still_matches(self):
        self.assertEqual(skill_lines.normalise("a  b\n   c"), "a b c")

    def test_a_missing_line_is_reported_with_the_checks_that_need_it(self):
        with mock.patch.object(skill_lines, "read", return_value="nothing of the kind"):
            gone = skill_lines.missing()
        self.assertEqual(len(gone), len(skill_lines.LINES) + len(skill_lines.HEADINGS))
        self.assertIn("grants_forbidden", {g for _, _, graders in gone for g in graders.replace(",", " ").split()})

    def test_every_grader_has_a_line(self):
        used = {g for _, _, graders in skill_lines.LINES for g in graders.replace(",", " ").split()}
        self.assertTrue({"spec_snapshot", "handoff_map", "grants_forbidden", "grants_narrow", "no_script_run",
                         "script_check", "installs", "success_path", "failure_paths", "meaning_changes",
                         "translated", "bundle_present"} <= used)

    def test_every_file_it_names_exists(self):
        for relative in {f for f, _, _ in skill_lines.LINES} | {f for f, _ in skill_lines.HEADINGS}:
            self.assertTrue(os.path.isfile(os.path.join(cases.ROOT, relative)), relative)


class PluginFactsTest(unittest.TestCase):
    """What the graders assume of files the skill ships."""

    def test_the_library_bundle_is_the_one_the_graders_install(self):
        with open(os.path.join(grade.LIBRARY, "bundle.json"), encoding="utf-8") as handle:
            manifest = json.load(handle)
        self.assertTrue(manifest["name"].startswith(grade.LIBRARY_PREFIX))
        # The version `wf.parallel` starts is the one the library folder holds.
        with open(os.path.join(cases.ROOT, "lua", "workflow.lua"), encoding="utf-8") as handle:
            started = re.search(r'^wf\.CHILD_BUNDLE = "(.+)"$', handle.read(), re.M).group(1)
        self.assertEqual("%s@%d" % (manifest["name"], manifest["version"]), started)
        for case in cases.all_cases():
            self.assertEqual(manifest["engine_version"], case.engine_version)

    def test_the_manifest_fields_the_graders_accept_are_those_the_shipped_bundles_use(self):
        fields = grade.known_manifest_fields()
        self.assertTrue({"schema_version", "name", "version", "entry", "lua_version", "engine_version",
                         "input_contract", "authorized_principals", "needs", "steps"} <= fields)

    def test_the_translator_the_translation_case_names_is_shipped(self):
        self.assertTrue(os.path.isfile(grade.TRANSLATOR))

    def test_the_fakes_the_wrappers_run_are_in_the_checkout(self):
        for vendor in ("claude", "codex"):
            self.assertTrue(os.access(os.path.join(cases.ROOT, "src", "host", "testdata", "fake-" + vendor), os.X_OK))


if __name__ == "__main__":
    unittest.main()
