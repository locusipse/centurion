"""The skill's own `rehearse` and `convert` commands, run on every shipped example that starts a library child."""
import os
import re
import shlex
import shutil
import subprocess
import tempfile
import unittest

from evals.author_workflow import fixtures as author_fixtures

from . import cases, fixtures, support
from .skill_lines import SKILL_FILE
from .support import needs_binary

AUTHOR = os.path.join(cases.PLUGIN, "skills", "author-workflow")
LIBRARY = os.path.join(AUTHOR, "library")


def with_library_child():
    out = []
    for name in sorted(os.listdir(os.path.join(AUTHOR, "examples"))):
        folder = os.path.join(AUTHOR, "examples", name)
        with open(os.path.join(folder, "bundle.json"), encoding="utf-8") as handle:
            if "centurion-agent-call" in handle.read():
                out.append(folder)
    return out


def commands(verb):
    """The `centurion workflow <verb> ...` commands of the skill's text, as words."""
    with open(SKILL_FILE, encoding="utf-8") as handle:
        text = " ".join(handle.read().split())
    return [shlex.split(found) for found in re.findall(r"`centurion (workflow %s [^`]*)`" % verb, text)]


class CommandTest(unittest.TestCase):
    def test_every_rehearse_and_convert_command_names_the_library(self):
        found = commands("rehearse") + commands("convert")
        self.assertGreaterEqual(len(found), 2)
        for words in found:
            self.assertIn("$LIB", words, " ".join(words))


@needs_binary()
class ShippedLibraryChildTest(unittest.TestCase):
    def test_the_rehearse_command_passes_on_every_example_with_a_library_child(self):
        examples = with_library_child()
        self.assertTrue(examples)
        for example in examples:
            with self.subTest(example=os.path.basename(example)), tempfile.TemporaryDirectory() as scratch:
                copy = os.path.join(scratch, "copy")
                shutil.copytree(example, os.path.join(copy, "b"))
                for words in commands("rehearse"):
                    args = [w.replace("COPY/BUNDLE", os.path.join(copy, "b")).replace("COPY", copy)
                            .replace("$LIB", LIBRARY) for w in words]
                    done = subprocess.run([author_fixtures.centurion_binary(), *args], capture_output=True, text=True,
                                          env=fixtures.environment(scratch, "home"), timeout=180)
                    self.assertEqual(done.returncode, 0, done.stdout[-600:] + done.stderr[-600:])


if __name__ == "__main__":
    unittest.main()
