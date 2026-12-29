"""Every bundle the plugin ships says what it does, and a rehearsal of it takes what its lists say and no more.

Each has a `rehearsal.json` whose cases reach every end. A case that ends `failed` gives the error `code` it ends
with and is named for it (`build_failed: the build script fails`), so a code of the Lua that no case reaches is found.
"""
import glob
import json
import os
import re
import shutil
import subprocess
import tempfile
import unittest

from . import cases
from .support import binary, needs_binary

LIBRARY = os.path.join(cases.SKILL, "library")
# A code the bundle's own Lua fails with, as a literal.
FAIL_CODE = re.compile(r'(?:wf\.fail\(\s*|\bcode\s*=\s*)"([a-z0-9_]+)"\s*[,})]')


def shipped():
    """Every directory of the plugin that holds a manifest."""
    return sorted(os.path.dirname(p) for p in glob.glob(os.path.join(cases.PLUGIN, "**", "bundle.json"), recursive=True))


def load(path):
    with open(path, encoding="utf-8") as handle:
        return json.load(handle)


def rehearse(folder, home):
    env = {k: v for k, v in os.environ.items() if not k.startswith("CENTURION_")}
    env.update(HOME=home, CENTURION_HOME=os.path.join(home, "centurion"))
    return subprocess.run([binary(), "workflow", "rehearse", folder, "--with", LIBRARY], capture_output=True, text=True,
                          env=env, timeout=180, stdin=subprocess.DEVNULL)


class ShippedManifestTest(unittest.TestCase):
    def test_there_are_shipped_bundles_in_the_library_and_the_examples(self):
        names = {os.path.relpath(folder, cases.SKILL).split(os.sep)[0] for folder in shipped()}
        self.assertEqual(names, {"library", "examples"})

    def test_every_manifest_says_what_it_does_and_what_its_gates_show(self):
        for folder in shipped():
            with self.subTest(bundle=os.path.relpath(folder, cases.SKILL)):
                manifest = load(os.path.join(folder, "bundle.json"))
                self.assertEqual(manifest["schema_version"], 2)
                self.assertNotIn("TODO", json.dumps(manifest))
                self.assertTrue(manifest["output_contract"]["required"], "the result has a shape")
                self.assertTrue(manifest["steps"] or self.takes_no_step(folder), "no step is listed")
                for gate in manifest["gates"]:
                    self.assertTrue(gate["shows"], gate["name"])
                self.assertTrue(os.path.isfile(os.path.join(folder, "rehearsal.json")))

    def test_the_isolated_child_claims_no_more_than_it_keeps(self):
        folder = os.path.join(LIBRARY, "agent-call-v3")
        manifest = load(os.path.join(folder, "bundle.json"))
        # A group with one isolated item runs every item through this bundle; the others write in the shared worktree.
        self.assertEqual(manifest["effects"]["never"], [])
        self.assertIn("when the request asks for one", manifest["purpose"])
        asked = {c["input"].get("isolation") for c in load(os.path.join(folder, "rehearsal.json"))["cases"]}
        self.assertEqual(asked, {None, "worktree"})

    @staticmethod
    def takes_no_step(folder):
        with open(os.path.join(folder, "main.lua"), encoding="utf-8") as handle:
            text = handle.read()
        return not re.search(r"\bworkflow\.(activity|try_activity|child|children|interact)\b|\bwf\.(agent|model|tool_loop|"
                             r"parallel|gate|changes|run_child)\b", text)


@needs_binary()
class ShippedRehearsalTest(unittest.TestCase):
    def setUp(self):
        self.scratch = tempfile.TemporaryDirectory()
        self.addCleanup(self.scratch.cleanup)

    def copy(self, folder):
        """A copy of a bundle beside copies of its neighbours, which a child run may name."""
        root = tempfile.mkdtemp(dir=self.scratch.name)
        shutil.copytree(os.path.dirname(folder), os.path.join(root, "bundles"))
        return os.path.join(root, "bundles", os.path.basename(folder))

    def test_a_rehearsal_takes_every_listed_step_gate_and_child_and_no_other(self):
        for folder in shipped():
            with self.subTest(bundle=os.path.relpath(folder, cases.SKILL)):
                done = rehearse(folder, self.scratch.name)
                self.assertEqual(done.returncode, 0, done.stdout + done.stderr)
                self.assertNotIn("not reached:", done.stdout)

    def test_the_failed_cases_end_as_named_and_reach_every_code_of_the_lua(self):
        # The rehearsal holds each case to its `code`; here each failing one has the code its name starts with.
        for folder in shipped():
            with self.subTest(bundle=os.path.relpath(folder, cases.SKILL)):
                failing = [c for c in load(os.path.join(folder, "rehearsal.json"))["cases"] if c.get("ends") == "failed"]
                for case in failing:
                    self.assertEqual(case.get("code"), case["name"].split(":")[0], case["name"])
                with open(os.path.join(folder, "main.lua"), encoding="utf-8") as handle:
                    wanted = set(FAIL_CODE.findall(handle.read()))
                self.assertLessEqual(wanted, {c.get("code") for c in failing})

    def test_a_step_a_gate_or_a_child_that_is_not_listed_fails_the_rehearsal(self):
        for example, field in (("check", "steps"), ("hold-for-review", "gates"), ("sequence", "children")):
            with self.subTest(field=field):
                copy = self.copy(os.path.join(cases.SKILL, "examples", example))
                manifest = load(os.path.join(copy, "bundle.json"))
                self.assertTrue(manifest[field])
                manifest[field] = []
                if field == "gates":
                    manifest["steps"] = [s for s in manifest["steps"] if s["kind"] != "gate"]
                with open(os.path.join(copy, "bundle.json"), "w", encoding="utf-8") as handle:
                    json.dump(manifest, handle)
                done = rehearse(copy, self.scratch.name)
                self.assertNotEqual(done.returncode, 0)
                self.assertIn("not listed: %s " % field.rstrip("s") if field != "children" else "not listed: child ",
                              done.stderr)


if __name__ == "__main__":
    unittest.main()
